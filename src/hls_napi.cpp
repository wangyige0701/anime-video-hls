// hls_napi.cpp

#include <hls_napi.h>
#include <hls_ts_worker.h>

Napi::Object HlsNapi::Init(Napi::Env env, Napi::Object exports) {
    Napi::Function ctor = DefineClass(env, "Hls", {
        InstanceMethod("size", &HlsNapi::size),
        InstanceMethod("master", &HlsNapi::master),
        InstanceMethod("media_m3u8", &HlsNapi::media_m3u8),
        InstanceMethod("ts", &HlsNapi::ts),
        InstanceMethod("subtitle_m3u8", &HlsNapi::subtitle_m3u8),
        InstanceMethod("subtitle", &HlsNapi::subtitle),

        InstanceMethod("destroy", &HlsNapi::destroy),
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

        if (options.Has("mediaM3u8Name") && options.Get("mediaM3u8Name").IsString()) {
            media_m3u8_name = options.Get("mediaM3u8Name").As<Napi::String>().Utf8Value();
        }

        if (options.Has("subtitleM3u8Name") && options.Get("subtitleM3u8Name").IsString()) {
            subtitle_m3u8_name = options.Get("subtitleM3u8Name").As<Napi::String>().Utf8Value();
        }
    }

    if (duration < 1) {
        Napi::TypeError::New(env, "options.segmentMinDuration must be greater than or equal to 1").ThrowAsJavaScriptException();
        return;
    }

    hls = std::make_unique<Hls>(path, static_cast<int>(duration), media_m3u8_name, subtitle_m3u8_name);
}

HlsNapi::~HlsNapi() {
    hls.reset();
}

Napi::Value HlsNapi::master(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();

    std::vector<uint8_t> buffer = hls->master();

    if (buffer.empty()) {
        return env.Null();
    }

    return Napi::Buffer<uint8_t>::Copy(env, buffer.data(), buffer.size());
}

Napi::Value HlsNapi::media_m3u8(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();

    std::vector<uint8_t> buffer = hls->media_m3u8();

    if (buffer.empty()) {
        return env.Null();
    }

    return Napi::Buffer<uint8_t>::Copy(env, buffer.data(), buffer.size());
}

Napi::Value HlsNapi::ts(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();

    if (info.Length() < 1 || !info[0].IsNumber()) {
        Napi::TypeError::New(env, "Expected a number for segment index").ThrowAsJavaScriptException();
        return env.Null();
    }

    int index = info[0].As<Napi::Number>().Int32Value();

    auto deferred = Napi::Promise::Deferred::New(env);

    auto worker = new TsWorker(env, hls.get(), index, deferred);
    worker->Queue();

    return deferred.Promise();
}

Napi::Value HlsNapi::subtitle_m3u8(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();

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

Napi::Value HlsNapi::size(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    return Napi::Number::New(env, hls->size());
}

Napi::Value HlsNapi::destroy(const Napi::CallbackInfo& info) {
    hls.reset();
    return info.Env().Undefined();
}

Napi::Object Init(Napi::Env env, Napi::Object exports) {
    return HlsNapi::Init(env, exports);
}

NODE_API_MODULE(hls, Init)
