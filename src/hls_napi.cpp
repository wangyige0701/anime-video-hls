// hls_napi.cpp

#include <hls_napi.h>
#include <hls_ts_worker.h>
#include <hls_image_task_pool.h>
#include <hls_napi_options.h>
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

// 在 JS 主线程读取必填索引，只接受 0..INT_MAX 的有限整数；不使用 Int32Value 隐式截断或回绕。
// 成功才修改 result；失败设置 JS TypeError 并返回 false，调用方必须在创建 Worker/读取字幕前短路。
// 此处只校验数值形态，不判断媒体是否存在对应分片或字幕流，实际范围由 Hls 查询处理。
bool readNonNegativeIndex(const Napi::CallbackInfo& info, size_t position, int& result, const char* message) {
    Napi::Env env = info.Env();
    if (info.Length() <= position || !info[position].IsNumber()) {
        Napi::TypeError::New(env, message).ThrowAsJavaScriptException();
        return false;
    }
    const double value = info[position].As<Napi::Number>().DoubleValue();
    if (!std::isfinite(value) || std::floor(value) != value || value < 0 ||
        value > std::numeric_limits<int>::max()) {
        Napi::TypeError::New(env, "Index must be a non-negative integer").ThrowAsJavaScriptException();
        return false;
    }
    result = static_cast<int>(value);
    return true;
}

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

    Napi::Env env = info.Env();
    // 先构造带兼容默认值的原生配置，再由独立解析模块覆盖 JS 明确提供的字段。
    // parse 返回 false 时已经设置 JS TypeError，此处必须停止，避免创建部分配置的 Hls 实例。
    HlsNapiConstructorOptions options(env);
    Napi::Value options_value = info.Length() >= 2 ? info[1] : env.Undefined();
    if (!parseHlsConstructorOptions(env, options_value, options)) {
        return;
    }

    Hls::LogCallback log_callback = nullptr;

    if (options.on_log.IsFunction()) {
        // ThreadSafeFunction 是 Node-API 提供的跨线程 JS 回调桥。
        // ts(index) 会在 AsyncWorker 后台线程执行，不能直接调用普通 Napi::Function。
        log_tsfn = std::make_shared<Napi::ThreadSafeFunction>(
            Napi::ThreadSafeFunction::New(env, options.on_log.As<Napi::Function>(), "HlsLog", 0, 1)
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

    // 参数校验至此已经全部完成。Hls 负责把 image 配置继续传给 HlsImageTrack，
    // imageMaxConcurrency 则留在 N-API 层，用于首次 image(index) 时创建专用线程池。
    hls = std::make_shared<Hls>(
        info[0].As<Napi::String>().Utf8Value(),
        options.segment_min_duration,
        options.media_m3u8_name,
        options.subtitle_m3u8_name,
        log_callback,
        options.context_pool_size,
        options.image_m3u8_name,
        options.image
    );
    task_state = std::make_shared<HlsTaskState>(options.context_pool_size);
    image_max_concurrency = options.image_max_concurrency;
}

// JS 包装对象回收时先停止图片池接收任务，再释放本实例的 Hls 和日志桥引用。
// 已提交任务仍持有共享资源；图片池成员随后析构并 join 线程，此入口不能像 destroy() 一样返回等待 Promise。
HlsNapi::~HlsNapi() {
    if (image_task_pool) {
        image_task_pool->stop();
    }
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

// TS 请求先验证实例和非负整数索引，再交给原有全局调度器；参数错误不会创建或排队 Worker。
// 成功提交后返回异步 Buffer Promise，任务完成回调负责释放 TS 槽位并通知 destroy() 的等待者。
Napi::Value HlsNapi::ts(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!ensureHls(env)) {
        return env.Null();
    }

    int index = 0;
    if (!readNonNegativeIndex(info, 0, index, "Expected a number for segment index")) {
        return env.Null();
    }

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

// 参数是 master URI 中的 FFmpeg 输入流序号，不是字幕轨道的排列位置；校验失败立即停止查询。
// 有效索引交给 Hls 同步查找 playlist，不存在的轨道返回 null，不为此创建后台任务。
Napi::Value HlsNapi::subtitle_m3u8(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!ensureHls(env)) {
        return env.Null();
    }

    int stream_index = 0;
    if (!readNonNegativeIndex(info, 0, stream_index, "Expected a number for stream index")) {
        return env.Null();
    }

    std::vector<uint8_t> buffer = hls->subtitle_m3u8(stream_index);

    if (buffer.empty()) {
        return env.Null();
    }

    return Napi::Buffer<uint8_t>::Copy(env, buffer.data(), buffer.size());
}

// 按 FFmpeg 输入流序号和共享的视频分片索引读取 WebVTT；两个参数都验证通过后才访问 Hls。
// 非法数值抛 JS TypeError，合法但不存在的轨道/分片返回 null；这里只读取结果，不重新推导时间边界。
Napi::Value HlsNapi::subtitle(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!ensureHls(env)) {
        return env.Null();
    }

    int stream_index = 0;
    int index = 0;
    if (!readNonNegativeIndex(info, 0, stream_index, "Expected a number for stream index") ||
        !readNonNegativeIndex(info, 1, index, "Expected a number for segment index")) {
        return env.Null();
    }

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

// 显式销毁在 JS 线程停止图片接单并释放实例引用，已提交的 TS/图片任务继续完成，不在这里取消。
// 返回的 Promise 合并两类结果交付通知；它等待原生 resolve/reject，不等待用户的 then 回调或线程 join。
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

    Napi::Promise image_completion;
    if (image_task_pool) {
        // 停止接收新图片任务，已提交任务仍会完成并通过各自的 shared_ptr 保持 Hls 存活。
        image_task_pool->stop();
        image_completion = image_task_pool->waitForIdle(env);
    } else {
        // 从未请求图片时直接视为空闲，不为了销毁而实例化图片池，保持懒加载边界。
        auto deferred = Napi::Promise::Deferred::New(env);
        deferred.Resolve(env.Undefined());
        image_completion = deferred.Promise();
    }
    // 两类等待者登记后再释放包装对象的引用；后续接口由 ensureHls 拒绝，已有任务由 shared_ptr 保活。
    hls.reset();
    if (log_tsfn) {
        // 手动 destroy 时同样释放 onLog 桥，避免 JS 回调资源悬挂。
        log_tsfn->Release();
        log_tsfn.reset();
    }
    // 聚合的是空闲通知而非各任务的结果，图片生成失败仍由原 image() Promise 报告。
    // Promise.all 原样返回两个通知的结果，因此成功值为 [undefined, undefined]，不是单个 undefined。
    Napi::Array promises = Napi::Array::New(env, 2);
    promises.Set(uint32_t{0}, completion);
    promises.Set(uint32_t{1}, image_completion);
    Napi::Object promise_constructor = env.Global().Get("Promise").As<Napi::Object>();
    Napi::Function all = promise_constructor.Get("all").As<Napi::Function>();
    return all.Call(promise_constructor, { promises });
}

Napi::Value HlsNapi::configure(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 1 || !info[0].IsObject()) {
        Napi::TypeError::New(env, "Expected an object for Hls.configure options").ThrowAsJavaScriptException();
        return env.Null();
    }

    Napi::Object options = info[0].As<Napi::Object>();
    // 默认产品上限为 64；解析失败时保持调度器现有配置，不把超限的临时读取值用于扩大 TS 并发。
    // 写入的是进程级调度器：影响所有 Hls 实例，重复调用以后一次为准；
    // 服务端在模块加载时配置一次即可，不需要随实例构造反复设置。
    int global_segment_concurrency = 0;
    if (!readRequiredPositiveIntegerOption(env, options, "globalSegmentConcurrency", global_segment_concurrency)) {
        return env.Null();
    }

    TsTaskScheduler::instance().configure(global_segment_concurrency);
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
