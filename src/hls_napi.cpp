// hls_napi.cpp

#include <hls_napi.h>
#include <hls_ts_worker.h>
#include <hls_image_task_pool.h>
#include <FFmpegLog.h>

#include <cmath>
#include <limits>

namespace {

// 原生线程投递到 JS 线程的数据包。
// ThreadSafeFunction 的回调是异步执行的，所以 level/message 需要复制出来，不能引用临时字符串。
struct LogMessage {
    std::string level;
    std::string message;
};

}

Napi::Object HlsNapi::Init(Napi::Env env, Napi::Object exports) {
    // addon 加载时只注册一次全局 FFmpeg callback，后续由 Hls 操作作用域绑定实例日志。
    initFFmpegLogging();

    Napi::Function ctor = DefineClass(env, "Hls", {
        InstanceMethod("size", &HlsNapi::size),
        InstanceMethod("master", &HlsNapi::master),
        InstanceMethod("media_m3u8", &HlsNapi::media_m3u8),
        InstanceMethod("ts", &HlsNapi::ts),
        InstanceMethod("subtitle_m3u8", &HlsNapi::subtitle_m3u8),
        InstanceMethod("subtitle", &HlsNapi::subtitle),
        InstanceMethod("image_m3u8", &HlsNapi::image_m3u8),
        InstanceMethod("image_init", &HlsNapi::image_init),
        InstanceMethod("image", &HlsNapi::image),

        InstanceMethod("destroy", &HlsNapi::destroy),

        StaticMethod("configure", &HlsNapi::configure),
    });

    exports.Set("Hls", ctor);
    return exports;
}

HlsNapi::HlsNapi(const Napi::CallbackInfo& info) : Napi::ObjectWrap<HlsNapi>(info) {
    if (info.Length() < 1 || !info[0].IsString()) {
        Napi::TypeError::New(info.Env(), "Expected a string for file path").ThrowAsJavaScriptException();
        return;
    }

    if (info.Length() >= 2 && !info[1].IsObject()) {
        Napi::TypeError::New(info.Env(), "Expected an object for options").ThrowAsJavaScriptException();
        return;
    }

    Napi::Env env = info.Env();

    // 视频路径
    Napi::String inputPath = info[0].As<Napi::String>();
    std::string path = inputPath.Utf8Value();

    // 切片时长
    int64_t duration = 2;
    std::string media_m3u8_name = "media";
    std::string subtitle_m3u8_name = "subtitle";
    std::string image_m3u8_name = "image";
    Hls::LogCallback log_callback = nullptr;
    int64_t context_pool_size = 1;
    int64_t image_max_concurrency = 1;

    if (info.Length() >= 2) {
        Napi::Object options = info[1].As<Napi::Object>();

        if (options.Has("segmentMinDuration")) {
            Napi::Value segmentMinDuration = options.Get("segmentMinDuration");
            if (!segmentMinDuration.IsNumber()) {
                Napi::TypeError::New(env, "Expected a number for options.segmentMinDuration").ThrowAsJavaScriptException();
                return;
            }
            duration = segmentMinDuration.As<Napi::Number>().Int64Value();
        }

        if (options.Has("contextPoolSize")) {
            Napi::Value contextPoolSize = options.Get("contextPoolSize");
            if (!contextPoolSize.IsNumber()) {
                Napi::TypeError::New(env, "Expected a number for options.contextPoolSize").ThrowAsJavaScriptException();
                return;
            }

            // 池大小会用于限制并发打开的 AVFormatContext 数量，因此要求是可安全转换为 C++ int 的正整数。
            double value = contextPoolSize.As<Napi::Number>().DoubleValue();
            if (!std::isfinite(value) || std::floor(value) != value || value < 1 || value > std::numeric_limits<int>::max()) {
                Napi::TypeError::New(env, "options.contextPoolSize must be a positive integer").ThrowAsJavaScriptException();
                return;
            }
            context_pool_size = static_cast<int64_t>(value);
        }

        if (options.Has("mediaM3u8Name") && options.Get("mediaM3u8Name").IsString()) {
            media_m3u8_name = options.Get("mediaM3u8Name").As<Napi::String>().Utf8Value();
        }

        if (options.Has("subtitleM3u8Name") && options.Get("subtitleM3u8Name").IsString()) {
            subtitle_m3u8_name = options.Get("subtitleM3u8Name").As<Napi::String>().Utf8Value();
        }

        if (options.Has("imageM3u8Name")) {
            Napi::Value imageM3u8Name = options.Get("imageM3u8Name");
            if (!imageM3u8Name.IsString()) {
                Napi::TypeError::New(env, "Expected a string for options.imageM3u8Name").ThrowAsJavaScriptException();
                return;
            }
            image_m3u8_name = imageM3u8Name.As<Napi::String>().Utf8Value();
            if (image_m3u8_name.empty()) {
                Napi::TypeError::New(env, "options.imageM3u8Name must not be empty").ThrowAsJavaScriptException();
                return;
            }
        }

        if (options.Has("imageMaxConcurrency")) {
            Napi::Value imageMaxConcurrency = options.Get("imageMaxConcurrency");
            if (!imageMaxConcurrency.IsNumber()) {
                Napi::TypeError::New(env, "Expected a number for options.imageMaxConcurrency").ThrowAsJavaScriptException();
                return;
            }
            double value = imageMaxConcurrency.As<Napi::Number>().DoubleValue();
            if (!std::isfinite(value) || std::floor(value) != value || value < 1 || value > std::numeric_limits<int>::max()) {
                Napi::TypeError::New(env, "options.imageMaxConcurrency must be a positive integer").ThrowAsJavaScriptException();
                return;
            }
            image_max_concurrency = static_cast<int64_t>(value);
        }

        if (options.Has("onLog")) {
            Napi::Value onLog = options.Get("onLog");
            if (!onLog.IsFunction()) {
                Napi::TypeError::New(env, "Expected a function for options.onLog").ThrowAsJavaScriptException();
                return;
            }

            // ThreadSafeFunction 是 Node-API 提供的跨线程 JS 回调桥。
            // ts(index) 会在 AsyncWorker 后台线程执行，不能直接调用普通 Napi::Function。
            log_tsfn = std::make_shared<Napi::ThreadSafeFunction>(
                Napi::ThreadSafeFunction::New(env, onLog.As<Napi::Function>(), "HlsLog", 0, 1)
            );

            // Hls 只保存普通 C++ 回调；这里用 weak_ptr 避免 destroy/析构后后台日志还强行持有 JS 回调。
            std::weak_ptr<Napi::ThreadSafeFunction> weak_log_tsfn = log_tsfn;
            log_callback = [weak_log_tsfn](const std::string& level, const std::string& message) {
                auto tsfn = weak_log_tsfn.lock();
                if (!tsfn) {
                    return;
                }

                // NonBlockingCall 只是把任务投递给 JS 线程；因此数据需要堆分配，并在 JS 回调执行后释放。
                auto* data = new LogMessage{level, message};
                napi_status status = tsfn->NonBlockingCall(data, [](Napi::Env env, Napi::Function jsCallback, LogMessage* data) {
                    // Node 端收到的参数为 onLog(level, message)。
                    jsCallback.Call({
                        Napi::String::New(env, data->level),
                        Napi::String::New(env, data->message),
                    });
                    delete data;
                });

                // 如果投递失败，JS 回调不会执行，需要在当前线程释放 data，避免内存泄漏。
                if (status != napi_ok) {
                    delete data;
                }
            };
        }
    }

    if (duration < 1) {
        Napi::TypeError::New(env, "options.segmentMinDuration must be greater than or equal to 1").ThrowAsJavaScriptException();
        return;
    }

    hls = std::make_shared<Hls>(
        path,
        static_cast<int>(duration),
        media_m3u8_name,
        subtitle_m3u8_name,
        log_callback,
        static_cast<int>(context_pool_size),
        image_m3u8_name
    );
    task_state = std::make_shared<HlsTaskState>(static_cast<int>(context_pool_size));
    this->image_max_concurrency = static_cast<int>(image_max_concurrency);
}

HlsNapi::~HlsNapi() {
    hls.reset();
    if (log_tsfn) {
        // Release 告诉 Node 这个线程安全回调不再被原生侧持有，允许事件循环后续清理资源。
        log_tsfn->Release();
        log_tsfn.reset();
    }
}

Napi::Value HlsNapi::master(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!ensureHls(env)) {
        return env.Null();
    }

    std::vector<uint8_t> buffer = hls->master();

    if (buffer.empty()) {
        return env.Null();
    }

    return Napi::Buffer<uint8_t>::Copy(env, buffer.data(), buffer.size());
}

Napi::Value HlsNapi::media_m3u8(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!ensureHls(env)) {
        return env.Null();
    }

    std::vector<uint8_t> buffer = hls->media_m3u8();

    if (buffer.empty()) {
        return env.Null();
    }

    return Napi::Buffer<uint8_t>::Copy(env, buffer.data(), buffer.size());
}

Napi::Value HlsNapi::ts(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!ensureHls(env)) {
        return env.Null();
    }

    if (info.Length() < 1 || !info[0].IsNumber()) {
        Napi::TypeError::New(env, "Expected a number for segment index").ThrowAsJavaScriptException();
        return env.Null();
    }

    int index = info[0].As<Napi::Number>().Int32Value();

    auto deferred = Napi::Promise::Deferred::New(env);

    // Worker 持有 shared_ptr<Hls>，destroy() 释放 JS 实例所有权后，正在排队或运行的切片仍可安全结束。
    auto worker = new TsWorker(
        env,
        hls,
        index,
        deferred,
        [state = task_state](Napi::Env callback_env) {
            TsTaskScheduler::instance().complete(state, callback_env);
        }
    );
    TsTaskScheduler::instance().submit(worker, task_state);

    return deferred.Promise();
}

Napi::Value HlsNapi::subtitle_m3u8(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!ensureHls(env)) {
        return env.Null();
    }

    if (info.Length() < 1 || !info[0].IsNumber()) {
        Napi::TypeError::New(env, "Expected a number for stream index").ThrowAsJavaScriptException();
        return env.Null();
    }

    int stream_index = info[0].As<Napi::Number>().Int32Value();

    std::vector<uint8_t> buffer = hls->subtitle_m3u8(stream_index);

    if (buffer.empty()) {
        return env.Null();
    }

    return Napi::Buffer<uint8_t>::Copy(env, buffer.data(), buffer.size());
}

Napi::Value HlsNapi::subtitle(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!ensureHls(env)) {
        return env.Null();
    }

    if (info.Length() < 2 || !info[0].IsNumber() || !info[1].IsNumber()) {
        Napi::TypeError::New(env, "Expected a number for stream index and a number for segment index").ThrowAsJavaScriptException();
        return env.Null();
    }

    int stream_index = info[0].As<Napi::Number>().Int32Value();
    int index = info[1].As<Napi::Number>().Int32Value();

    std::vector<uint8_t> buffer = hls->subtitle(stream_index, index);

    if (buffer.empty()) {
        return env.Null();
    }

    return Napi::Buffer<uint8_t>::Copy(env, buffer.data(), buffer.size());
}

Napi::Value HlsNapi::image_m3u8(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!ensureHls(env)) {
        return env.Null();
    }
    std::vector<uint8_t> buffer = hls->image_m3u8();
    return buffer.empty()
        ? env.Null()
        : Napi::Buffer<uint8_t>::Copy(env, buffer.data(), buffer.size());
}

Napi::Value HlsNapi::image_init(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!ensureHls(env)) {
        return env.Null();
    }
    try {
        std::vector<uint8_t> buffer = hls->image_init();
        return buffer.empty()
            ? env.Null()
            : Napi::Buffer<uint8_t>::Copy(env, buffer.data(), buffer.size());
    } catch (const std::exception& error) {
        Napi::Error::New(env, error.what()).ThrowAsJavaScriptException();
        return env.Null();
    }
}

Napi::Value HlsNapi::image(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!ensureHls(env)) {
        return env.Null();
    }
    if (info.Length() < 1 || !info[0].IsNumber()) {
        Napi::TypeError::New(env, "Expected a number for image segment index").ThrowAsJavaScriptException();
        return env.Null();
    }
    double value = info[0].As<Napi::Number>().DoubleValue();
    if (!std::isfinite(value) || std::floor(value) != value || value < 0 || value > std::numeric_limits<int>::max()) {
        Napi::TypeError::New(env, "Image segment index must be a non-negative integer").ThrowAsJavaScriptException();
        return env.Null();
    }

    // 专用线程池在 Node 首次真正请求图片时才创建；仅请求 master/image m3u8/init 不创建线程。
    if (!image_task_pool) {
        image_task_pool = std::make_unique<HlsImageTaskPool>(image_max_concurrency);
    }
    return image_task_pool->submit(env, hls, static_cast<int>(value));
}

Napi::Value HlsNapi::size(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!ensureHls(env)) {
        return env.Null();
    }
    return Napi::Number::New(env, hls->size());
}

Napi::Value HlsNapi::destroy(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    Napi::Promise completion;
    if (task_state) {
        completion = task_state->waitForIdle(env);
    } else {
        auto deferred = Napi::Promise::Deferred::New(env);
        deferred.Resolve(env.Undefined());
        completion = deferred.Promise();
    }

    if (image_task_pool) {
        // 停止接收新图片任务，已提交任务仍会完成并通过各自的 shared_ptr 保持 Hls 存活。
        image_task_pool->stop();
    }
    hls.reset();
    if (log_tsfn) {
        // 手动 destroy 时同样释放 onLog 桥，避免 JS 回调资源悬挂。
        log_tsfn->Release();
        log_tsfn.reset();
    }
    return completion;
}

Napi::Value HlsNapi::configure(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 1 || !info[0].IsObject()) {
        Napi::TypeError::New(env, "Expected an object for Hls.configure options").ThrowAsJavaScriptException();
        return env.Null();
    }

    Napi::Object options = info[0].As<Napi::Object>();
    if (!options.Has("globalSegmentConcurrency")) {
        Napi::TypeError::New(env, "Expected options.globalSegmentConcurrency").ThrowAsJavaScriptException();
        return env.Null();
    }

    Napi::Value globalSegmentConcurrency = options.Get("globalSegmentConcurrency");
    if (!globalSegmentConcurrency.IsNumber()) {
        Napi::TypeError::New(env, "Expected a number for options.globalSegmentConcurrency").ThrowAsJavaScriptException();
        return env.Null();
    }

    double value = globalSegmentConcurrency.As<Napi::Number>().DoubleValue();
    if (!std::isfinite(value) || std::floor(value) != value || value < 1 || value > std::numeric_limits<int>::max()) {
        Napi::TypeError::New(env, "options.globalSegmentConcurrency must be a positive integer").ThrowAsJavaScriptException();
        return env.Null();
    }

    TsTaskScheduler::instance().configure(static_cast<int>(value));
    return env.Undefined();
}

bool HlsNapi::ensureHls(Napi::Env env) const {
    if (hls) {
        return true;
    }
    Napi::Error::New(env, "Hls instance has been destroyed").ThrowAsJavaScriptException();
    return false;
}

Napi::Object Init(Napi::Env env, Napi::Object exports) {
    return HlsNapi::Init(env, exports);
}

NODE_API_MODULE(hls, Init)
