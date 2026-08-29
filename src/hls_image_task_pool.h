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

    Napi::Promise submit(Napi::Env env, std::shared_ptr<Hls> hls, int index);
    void stop();

private:
    struct Task;

    void ensureThreads();
    void run();

    int max_threads;
    bool stopping = false;
    std::size_t active_tasks = 0;
    std::mutex mutex;
    std::condition_variable condition;
    std::deque<std::unique_ptr<Task>> tasks;
    std::vector<std::thread> threads;
};
