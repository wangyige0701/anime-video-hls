// hls_task_scheduler.h

#pragma once

#include <napi.h>

#include <deque>
#include <memory>
#include <vector>

class TsWorker;

// 一个 HlsNapi 实例对应一个状态对象。调度器和 Worker 共同持有它，
// 因此即使 JS 对象已经 destroy，仍可准确等待该实例已提交的切片任务结束。
class HlsTaskState {
public:
    explicit HlsTaskState(int max_concurrency);

    bool canStart() const;
    void enqueue();
    void start();
    void complete(Napi::Env env);

    // destroy() 返回的 Promise 会在该实例所有排队和运行中的 TS 任务结束后 resolve。
    Napi::Promise waitForIdle(Napi::Env env);

private:
    void resolveIdleWaiters(Napi::Env env);

    int max_concurrency;
    size_t pending_count = 0;
    size_t running_count = 0;
    std::vector<Napi::Promise::Deferred> idle_waiters;
};

// 全局调度器只在 Node 的 JS 主线程调用：ts() 负责提交，AsyncWorker 的 OnOK/OnError
// 也会回到该线程完成。它在 Worker 入 libuv 线程池之前限流，避免线程先被阻塞等待池资源。
class TsTaskScheduler {
public:
    static TsTaskScheduler& instance();

    // 设置进程级 TS 并发上限，对所有 HlsNapi 实例生效。
    //
    // 配置是全局且可覆盖的：重复调用以后一次为准，所以调用方应在启动时设置一次，
    // 不要按实例或按请求反复调整，否则不同实例会互相改写对方看到的配额。
    // 与类内其他入口一样只能在 JS 主线程调用——调度器内部没有锁，安全性来自这个前提。
    void configure(int max_concurrency);
    void submit(TsWorker* worker, std::shared_ptr<HlsTaskState> state);
    void complete(std::shared_ptr<HlsTaskState> state, Napi::Env env);

private:
    struct Task {
        TsWorker* worker;
        std::shared_ptr<HlsTaskState> state;
    };

    void schedule();

    int max_concurrency = 2;
    int running_count = 0;
    std::deque<Task> pending_tasks;
};
