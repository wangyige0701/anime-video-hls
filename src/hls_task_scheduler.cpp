// hls_task_scheduler.cpp

#include <hls_task_scheduler.h>
#include <hls_ts_worker.h>

#include <algorithm>

HlsTaskState::HlsTaskState(int max_concurrency)
    : max_concurrency(std::max(1, max_concurrency)) {}

bool HlsTaskState::canStart() const {
    return running_count < static_cast<size_t>(max_concurrency);
}

void HlsTaskState::enqueue() {
    pending_count++;
}

void HlsTaskState::start() {
    running_count++;
}

void HlsTaskState::complete(Napi::Env env) {
    if (running_count > 0) {
        running_count--;
    }
    if (pending_count > 0) {
        pending_count--;
    }
    resolveIdleWaiters(env);
}

Napi::Promise HlsTaskState::waitForIdle(Napi::Env env) {
    Napi::Promise::Deferred deferred = Napi::Promise::Deferred::New(env);
    Napi::Promise promise = deferred.Promise();

    if (pending_count == 0) {
        deferred.Resolve(env.Undefined());
    } else {
        idle_waiters.push_back(deferred);
    }
    return promise;
}

void HlsTaskState::resolveIdleWaiters(Napi::Env env) {
    if (pending_count != 0) {
        return;
    }

    for (auto& deferred : idle_waiters) {
        deferred.Resolve(env.Undefined());
    }
    idle_waiters.clear();
}

TsTaskScheduler& TsTaskScheduler::instance() {
    static TsTaskScheduler scheduler;
    return scheduler;
}

void TsTaskScheduler::configure(int max_concurrency_value) {
    max_concurrency = std::max(1, max_concurrency_value);
    schedule();
}

void TsTaskScheduler::submit(TsWorker* worker, std::shared_ptr<HlsTaskState> state) {
    state->enqueue();
    pending_tasks.push_back({worker, std::move(state)});
    schedule();
}

void TsTaskScheduler::complete(std::shared_ptr<HlsTaskState> state, Napi::Env env) {
    if (running_count > 0) {
        running_count--;
    }
    state->complete(env);
    schedule();
}

void TsTaskScheduler::schedule() {
    // 队头任务可能被自身实例的 contextPoolSize 限制；跳过它，优先启动其它实例的任务，
    // 避免一个视频的请求积压阻塞其它视频。
    while (running_count < max_concurrency) {
        auto task = std::find_if(pending_tasks.begin(), pending_tasks.end(), [](const Task& candidate) {
            return candidate.state->canStart();
        });
        if (task == pending_tasks.end()) {
            return;
        }

        Task next = std::move(*task);
        pending_tasks.erase(task);
        next.state->start();
        running_count++;
        next.worker->Queue();
    }
}
