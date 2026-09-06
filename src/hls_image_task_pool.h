#pragma once

#include <napi.h>

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

class Hls;

// 图片任务使用独立 std::thread，不占用 libuv 线程池。线程在第一次 image(index)
// 调用时才创建，数量由 Node 构造参数 imageMaxConcurrency 限制。
class HlsImageTaskPool {
public:
    explicit HlsImageTaskPool(int max_threads);
    ~HlsImageTaskPool();

    HlsImageTaskPool(const HlsImageTaskPool&) = delete;
    HlsImageTaskPool& operator=(const HlsImageTaskPool&) = delete;

    // 提交时只入队并返回 Promise；shared_ptr 保证 Node destroy() 后任务仍可安全使用 Hls。
    Napi::Promise submit(Napi::Env env, std::shared_ptr<Hls> hls, int index);

    // 停止接收新任务并唤醒线程；已入队任务仍会处理完，析构函数再 join 所有线程。
    void stop();
    // JS 主线程登记结果交付等待；销毁调用方先 stop()，此 Promise 不表示线程已 join。
    Napi::Promise waitForIdle(Napi::Env env);

private:
    struct Task;
    struct IdleState;

    // 调用方必须持有 mutex。线程数按“运行中 + 排队中”的实际需求增长，且不超过 max_threads。
    void ensureThreads();
    void run();
    // 仅由 JS 完成回调调用，扣减待交付数量并在归零时 resolve 全部空闲等待者。
    static void taskFinished(const std::shared_ptr<IdleState>& state, Napi::Env env);

    int max_threads;
    bool stopping = false;

    // 以下队列和计数均由 mutex 保护；active_tasks 不包含尚未从 tasks 取出的任务。
    std::size_t active_tasks = 0;
    std::mutex mutex;
    std::condition_variable condition;
    std::deque<std::unique_ptr<Task>> tasks;
    std::vector<std::thread> threads;
    // 与完成回调共享生命周期；JS 交付可能晚于后台 Task 或池对象销毁。
    std::shared_ptr<IdleState> idle_state;
};
