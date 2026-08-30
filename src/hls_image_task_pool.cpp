#include <hls_image_task_pool.h>
#include <Hls.h>

#include <exception>
#include <algorithm>
#include <string>
#include <utility>

namespace {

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
    Napi::ThreadSafeFunction completion;
};

HlsImageTaskPool::HlsImageTaskPool(int max_threads)
    : max_threads(std::max(1, max_threads)) {}

HlsImageTaskPool::~HlsImageTaskPool() {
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
        ensureThreads();
    }
    condition.notify_one();
    return deferred.Promise();
}

void HlsImageTaskPool::ensureThreads() {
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
            if (stopping && tasks.empty()) {
                return;
            }
            task = std::move(tasks.front());
            tasks.pop_front();
            ++active_tasks;
        }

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
