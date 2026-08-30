#include <hls_image_task_pool.h>
#include <Hls.h>

#include <exception>
#include <algorithm>
#include <string>
#include <utility>

namespace {

    // 线程安全由三层共同保证：
    // 1. mutex 统一保护 stopping、tasks、active_tasks 和线程扩容决策；条件变量只负责唤醒，
    //    worker 每次醒来仍在同一把锁下检查谓词并领取任务。
    // 2. Task 使用 unique_ptr 从队列移动给单个 worker，ImageResult 也只有当前 worker 与随后
    //    的 JS 主线程回调按顺序接管，不会被多个线程同时读写。
    // 3. 后台线程只调用允许跨线程使用的 TSFN NonBlockingCall/Release；Promise 和 Buffer
    //    等普通 N-API 操作全部通过 TSFN 回到 JS 主线程执行。
    // Hls 内部图片缓存、decoder session pool 的并发则由 HlsImageTrack 自己的互斥锁负责。

    // 原生线程不能直接创建或操作 JS 值，因此先把二进制结果或错误文本放到堆对象中，
    // 再通过 ThreadSafeFunction 把所有权交给 JS 主线程回调。
    struct ImageResult {
        std::vector<uint8_t> data;
        std::string error;
    };

}

struct HlsImageTaskPool::Task {
    Task(
        std::shared_ptr<Hls> hls,
        int index,
        Napi::Promise::Deferred deferred,
        Napi::ThreadSafeFunction completion
    ) :
        hls(std::move(hls)),
        index(index),
        deferred(deferred),
        completion(completion) {}

    std::shared_ptr<Hls> hls;
    int index;
    Napi::Promise::Deferred deferred;

    // 每个任务独占一个 TSFN，用于在图片线程完成后 resolve/reject 对应的 Promise。
    Napi::ThreadSafeFunction completion;
};

HlsImageTaskPool::HlsImageTaskPool(int max_threads)
    : max_threads(std::max(1, max_threads)) {}

HlsImageTaskPool::~HlsImageTaskPool() {
    // stop() 只改变队列状态；join 保证对象成员在线程退出前始终有效。
    stop();
    for (std::thread& thread : threads) {
        if (thread.joinable()) {
            thread.join();
        }
    }
}

void HlsImageTaskPool::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex);
        // 与 submit() 检查 stopping 使用同一把锁，保证停止与入队之间有明确的先后顺序：
        // 锁内先看到 stopping 的提交会被拒绝，已经完成入队的任务则由 worker 继续排空。
        stopping = true;
    }
    condition.notify_all();
}

Napi::Promise HlsImageTaskPool::submit(Napi::Env env, std::shared_ptr<Hls> hls, int index) {
    Napi::Promise::Deferred deferred = Napi::Promise::Deferred::New(env);

    // submit() 在 JS 主线程调用，因此这里可以安全创建 N-API Function。这个返回 undefined 的
    // 函数是当前 ThreadSafeFunction 重载绑定的 jsCallback；Node 调度 complete 时会把它作为
    // 第二个参数传入，但 complete 不需要调用它，真正工作是直接在 JS 主线程 resolve/reject Promise。
    Napi::Function callback = Napi::Function::New(env, [](const Napi::CallbackInfo& info) {
        return info.Env().Undefined();
    });

    // maxQueueSize=0 表示 TSFN 内部队列不设长度上限；initialThreadCount=1 表示当前任务持有
    // 一个生产者引用，所以无论 NonBlockingCall 成功与否，任务结束时都必须恰好 Release() 一次。
    Napi::ThreadSafeFunction completion = Napi::ThreadSafeFunction::New(
        env,
        callback,
        "HlsImageResult",
        0,
        1
    );

    {
        std::lock_guard<std::mutex> lock(mutex);
        if (stopping) {
            completion.Release();
            deferred.Reject(Napi::Error::New(env, "Image task pool is stopping").Value());
            return deferred.Promise();
        }
        tasks.push_back(std::make_unique<Task>(
            std::move(hls),
            index,
            deferred,
            completion
        ));

        // 在持锁状态下同时观察 active_tasks 和 tasks，避免并发提交时超出实例线程上限。
        ensureThreads();
    }
    condition.notify_one();
    return deferred.Promise();
}

void HlsImageTaskPool::ensureThreads() {
    // 首次提交才创建线程；后续只有积压量超过现有线程数时才逐个扩容。
    const size_t desired_threads = std::min<size_t>(
        static_cast<size_t>(max_threads),
        active_tasks + tasks.size()
    );
    if (threads.capacity() < static_cast<size_t>(max_threads)) {
        threads.reserve(max_threads);
    }
    while (threads.size() < desired_threads) {
        threads.emplace_back(&HlsImageTaskPool::run, this);
    }
}

void HlsImageTaskPool::run() {
    while (true) {
        std::unique_ptr<Task> task;
        {
            std::unique_lock<std::mutex> lock(mutex);

            // wait 会原子地释放 mutex 并休眠，唤醒后重新加锁再检查谓词；循环语义由 wait(predicate)
            // 内部处理，因此虚假唤醒不会让 worker 在空队列上调用 front()。
            condition.wait(lock, [this] { return stopping || !tasks.empty(); });

            // stop 后继续消费已提交任务，只有队列排空才退出，避免遗留未完成的 Promise。
            if (stopping && tasks.empty()) {
                return;
            }
            task = std::move(tasks.front());
            tasks.pop_front();
            ++active_tasks;
        }

        // 图片解码、缩放、编码全部在专用原生线程执行，后台线程只写普通 C++ 数据。
        auto* result = new ImageResult();
        try {
            result->data = task->hls->image(task->index);
            if (result->data.empty()) {
                result->error = "Image segment was not found";
            }
        } catch (const std::exception& error) {
            result->error = error.what();
        } catch (...) {
            result->error = "Unknown image generation error";
        }

        auto deferred = task->deferred;
        auto complete = [deferred](Napi::Env env, Napi::Function, ImageResult* value) {
            if (!value->error.empty()) {
                deferred.Reject(Napi::Error::New(env, value->error).Value());
            } else {
                deferred.Resolve(Napi::Buffer<uint8_t>::Copy(
                    env,
                    value->data.data(),
                    value->data.size()
                ));
            }
            delete value;
            };

        // NonBlockingCall 成功后由主线程回调释放 result；调用失败时仍由当前线程回收，
        // 两条路径互斥，避免跨线程结果对象泄漏或重复释放。
        napi_status status = task->completion.NonBlockingCall(
            result,
            complete
        );
        task->completion.Release();
        if (status != napi_ok) {
            delete result;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);

            // 计数更新与 submit() 中的扩容计算使用同一把锁，避免并发观察到中间状态。
            --active_tasks;
        }
    }
}
