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
    // mutex 的 unlock/lock 还建立线程间 happens-before 关系：提交线程在解锁前写入 Task，
    // worker 成功加锁后即可看到完整任务，不需要再给 Task 字段添加原子变量。
    // Hls 内部图片缓存、decoder session pool 的并发则由 HlsImageTrack 自己的互斥锁负责。

    // 原生线程不能直接创建或操作 JS 值，因此先把二进制结果或错误文本放到堆对象中，
    // 再通过 ThreadSafeFunction 把所有权交给 JS 主线程回调。
    struct ImageResult {
        HlsImageTrack::ImageBuffer data;
        std::string error;
    };

}

// 空闲状态独立于线程池对象，由池、任务和 JS 完成回调共享，避免池析构后回调访问悬空的 this。
// pending 覆盖排队、执行和已投递但尚未交付的任务；它与仅统计后台执行的 active_tasks 不是同一口径。
// mutex 保护计数和等待列表；列表中的 Deferred 仅在 JS 主线程创建、登记和 resolve。
struct HlsImageTaskPool::IdleState {
    std::mutex mutex;
    std::size_t pending = 0;
    std::vector<Napi::Promise::Deferred> waiters;
};

struct HlsImageTaskPool::Task {
    // 接收 JS 提交入口创建的 Promise/TSFN 和已校验索引；共享 Hls 让 destroy() 后任务仍可生成图片。
    // Task 本身由队列/worker 独占，idle_state 还会被完成回调捕获，不依赖 Task 留到 JS 交付时才销毁。
    Task(
        std::shared_ptr<Hls> hls,
        int index,
        Napi::Promise::Deferred deferred,
        Napi::ThreadSafeFunction completion,
        std::shared_ptr<IdleState> idle_state
    ) :
        hls(std::move(hls)),
        index(index),
        deferred(deferred),
        completion(completion),
        idle_state(std::move(idle_state)) {}

    std::shared_ptr<Hls> hls;
    int index;
    Napi::Promise::Deferred deferred;

    // 每个任务独占一个 TSFN，用于在图片线程完成后 resolve/reject 对应的 Promise。
    Napi::ThreadSafeFunction completion;
    std::shared_ptr<IdleState> idle_state;
};

// N-API 已检查实例线程上限；此处仅保留至少一个线程的原生兜底，并创建空闲计数状态。
// 构造不创建 std::thread 或 decoder，首次 submit() 才按队列需求启动工作线程。
HlsImageTaskPool::HlsImageTaskPool(int max_threads)
    : max_threads(std::max(1, max_threads)), idle_state(std::make_shared<IdleState>()) {}

HlsImageTaskPool::~HlsImageTaskPool() {
    // stop() 只改变队列状态；std::thread::join() 阻塞等待对应 worker 退出，保证对象成员在线程
    // 使用完毕前不会析构。join 时不能持有 mutex，否则 worker 无法重新获得锁并走到退出分支。
    stop();
    for (std::thread& thread : threads) {
        if (thread.joinable()) {
            thread.join();
        }
    }
}

void HlsImageTaskPool::stop() {
    {
        // lock_guard 是作用域锁：构造时 lock，离开大括号时自动 unlock，异常路径也不会漏解锁。
        std::lock_guard<std::mutex> lock(mutex);
        // 与 submit() 检查 stopping 使用同一把锁，保证停止与入队之间有明确的先后顺序：
        // 锁内先看到 stopping 的提交会被拒绝，已经完成入队的任务则由 worker 继续排空。
        stopping = true;
    }

    // 状态已经在锁内发布后再唤醒全部 worker；notify_all() 本身不传递状态，worker 必须重新
    // 获取 mutex 并检查谓词。放在锁外还能避免被唤醒的线程立即阻塞在同一把锁上。
    condition.notify_all();
}

// 仅在 JS 主线程调用；空闲时立即 resolve，否则登记等待者，由最后一次结果交付统一唤醒。
// 本函数不停止接单也不阻塞线程；销毁方须先 stop()，才能把空闲通知解释为已接收任务的排空结果。
Napi::Promise HlsImageTaskPool::waitForIdle(Napi::Env env) {
    Napi::Promise::Deferred deferred = Napi::Promise::Deferred::New(env);
    std::lock_guard<std::mutex> lock(idle_state->mutex);
    if (idle_state->pending == 0) {
        deferred.Resolve(env.Undefined());
    } else {
        idle_state->waiters.push_back(deferred);
    }
    return deferred.Promise();
}

// 每个完成回调在 JS 线程交付图片结果后调用一次；生成失败但已 reject 的任务同样算完成。
// 只依赖共享状态而非池对象，保证后台 Task 已销毁或线程池已析构时仍可通知等待者。
void HlsImageTaskPool::taskFinished(const std::shared_ptr<IdleState>& state, Napi::Env env) {
    std::vector<Napi::Promise::Deferred> waiters;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->pending > 0) {
            --state->pending;
        }
        if (state->pending == 0) {
            waiters.swap(state->waiters);
        }
    }
    // 锁内取走整批等待者，锁外操作 JS Promise；避免把 N-API 调用放进状态互斥区。
    for (auto& waiter : waiters) {
        waiter.Resolve(env.Undefined());
    }
}

// JS 主线程把已校验索引和 Hls 共享引用交给专用图片池，返回本次结果的 Promise，不占用 TS Worker。
// stopping 时直接 reject 且不计入 pending；接单后由原生线程生成，再通过 TSFN 回到 JS 交付。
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
        // stopping 检查、任务入队和线程扩容属于一个不可分割的临界区，避免 stop() 插入其间，
        // 也避免多个 submit() 同时修改 deque/threads 或基于过期计数重复创建线程。
        std::lock_guard<std::mutex> lock(mutex);
        if (stopping) {
            completion.Release();
            deferred.Reject(Napi::Error::New(env, "Image task pool is stopping").Value());
            return deferred.Promise();
        }
        {
            // 外层队列锁确保 worker 尚未取走任务；先登记待交付数量，避免后台生成完成后才补记。
            // pending 不在 worker 退出计算阶段时扣减，而是在 JS 完成回调中扣减，覆盖跨线程投递间隙。
            std::lock_guard<std::mutex> idle_lock(idle_state->mutex);
            ++idle_state->pending;
        }
        tasks.push_back(std::make_unique<Task>(
            std::move(hls),
            index,
            deferred,
            completion,
            idle_state
        ));

        // 在持锁状态下同时观察 active_tasks 和 tasks，避免并发提交时超出实例线程上限。
        ensureThreads();
    }

    // 任务已经入队并释放 mutex 后只需唤醒一个 worker；一个任务只需要一个消费者领取。
    condition.notify_one();
    return deferred.Promise();
}

void HlsImageTaskPool::ensureThreads() {
    // 调用方持有 mutex，因此读取 active_tasks/tasks/threads 并创建新线程期间不会与其他提交竞争。
    // 首次提交才创建线程；后续只有积压量超过现有线程数时才逐个扩容。
    const size_t desired_threads = std::min<size_t>(
        static_cast<size_t>(max_threads),
        active_tasks + tasks.size()
    );
    if (threads.capacity() < static_cast<size_t>(max_threads)) {
        threads.reserve(max_threads);
    }
    while (threads.size() < desired_threads) {
        // emplace_back 创建后线程可能立即进入 run()，但它会先等待当前 submit() 释放 mutex，
        // 所以不会观察到尚未完成入队或计数更新的中间状态。
        threads.emplace_back(&HlsImageTaskPool::run, this);
    }
}

// 专用原生线程消费队列，生成失败先转成错误文本；后台仅操作原生数据和 TSFN，不能直接操作 JS 值。
// stop() 后仍排空已接收任务；active_tasks 用于线程扩容，结果交付状态由独立 pending 计数跟踪。
void HlsImageTaskPool::run() {
    while (true) {
        std::unique_ptr<Task> task;
        {
            // condition_variable::wait() 需要能够临时 unlock/relock，因此这里使用 unique_lock；
            // lock_guard 不暴露这种可控的解锁能力，不能传给 wait()。
            std::unique_lock<std::mutex> lock(mutex);

            // wait 会原子地释放 mutex 并休眠，唤醒后重新加锁再检查谓词；循环语义由 wait(predicate)
            // 内部处理，因此虚假唤醒不会让 worker 在空队列上调用 front()。
            condition.wait(lock, [this] { return stopping || !tasks.empty(); });

            // stop 后继续消费已提交任务，只有队列排空才退出，避免遗留未完成的 Promise。
            if (stopping && tasks.empty()) {
                return;
            }

            // front/pop 和 active_tasks 更新在同一临界区完成，确保一个 Task 只会被一个 worker 取走。
            task = std::move(tasks.front());
            tasks.pop_front();
            ++active_tasks;
        }

        // 离开上方作用域后 unique_lock 已释放。图片解码、缩放、编码耗时较长，必须在锁外执行，
        // 否则所有 worker 都会被同一把 mutex 串行化，submit()/stop() 也会长时间阻塞。
        auto* result = new ImageResult();
        try {
            result->data = task->hls->image(task->index);
            if (!result->data || result->data->empty()) {
                result->error = "Image segment was not found";
            }
        } catch (const std::exception& error) {
            result->error = error.what();
        } catch (...) {
            result->error = "Unknown image generation error";
        }

        // JS 回调可能晚于 Task 销毁执行，按值捕获 Deferred 和共享空闲状态，不捕获 Task 或池的 this。
        auto deferred = task->deferred;
        auto idle_state = task->idle_state;
        auto complete = [deferred, idle_state](Napi::Env env, Napi::Function, ImageResult* value) {
            try {
                if (!value->error.empty()) {
                    deferred.Reject(Napi::Error::New(env, value->error).Value());
                } else {
                    auto* owner = new HlsImageTrack::ImageBuffer(value->data);
                    deferred.Resolve(Napi::Buffer<uint8_t>::NewOrCopy(
                        env,
                        const_cast<uint8_t*>(owner->get()->data()),
                        owner->get()->size(),
                        [](Napi::Env, uint8_t*, HlsImageTrack::ImageBuffer* buffer) {
                            delete buffer;
                        },
                        owner
                    ));
                }
            } catch (...) {
                // 生成成功不代表 Buffer 分配/Promise 交付成功；此处尝试把交付异常转为本次请求的 reject。
                deferred.Reject(Napi::Error::New(env, "Failed to deliver image result").Value());
            }
            // 先 resolve/reject 图片 Promise 再标记完成，避免 destroy() 在结果尚未交给 JS 时提前结束。
            HlsImageTaskPool::taskFinished(idle_state, env);
            delete value;
        };

        // NonBlockingCall 成功后由主线程回调释放 result；调用失败时仍由当前线程回收，
        // 两条路径互斥，避免跨线程结果对象泄漏或重复释放。
        // 只有投递成功并执行 complete 才会减少 pending；当前失败分支只回收原生结果，不操作 JS 等待者。
        napi_status status = task->completion.NonBlockingCall(
            result,
            complete
        );
        task->completion.Release();
        if (status != napi_ok) {
            delete result;
        }
        {
            // 这里只需在固定作用域内做一次短更新，使用开销和语义更简单的 lock_guard。
            std::lock_guard<std::mutex> lock(mutex);

            // 计数更新与 submit() 中的扩容计算使用同一把锁，避免并发观察到中间状态。
            --active_tasks;
        }
    }
}
