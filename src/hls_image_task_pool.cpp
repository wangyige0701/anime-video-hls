#include <hls_image_task_pool.h>
#include <Hls.h>

#include <exception>
#include <algorithm>
#include <string>
#include <utility>

namespace {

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
        stopping = true;
    }
    condition.notify_all();
}

Napi::Promise HlsImageTaskPool::submit(Napi::Env env, std::shared_ptr<Hls> hls, int index) {
    Napi::Promise::Deferred deferred = Napi::Promise::Deferred::New(env);

    // JS callback 本身不承载业务逻辑，只为 TSFN 提供一次回到主线程的执行通道。
    Napi::Function callback = Napi::Function::New(env, [](const Napi::CallbackInfo& info) {
        return info.Env().Undefined();
    });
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
            --active_tasks;
        }
    }
}
