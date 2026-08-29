// hls_napi.h

#pragma once

#include <napi.h>
#include <Hls.h>
#include <hls_task_scheduler.h>

class HlsImageTaskPool;

class HlsNapi : public Napi::ObjectWrap<HlsNapi> {
public:
    static Napi::Object Init(Napi::Env env, Napi::Object exports);

    HlsNapi(const Napi::CallbackInfo& info);
    ~HlsNapi();

private:
    std::shared_ptr<Hls> hls;
    std::shared_ptr<HlsTaskState> task_state;
    std::shared_ptr<Napi::ThreadSafeFunction> log_tsfn;
    std::unique_ptr<HlsImageTaskPool> image_task_pool;
    int image_max_concurrency = 1;

    static Napi::Value configure(const Napi::CallbackInfo& info);
    bool ensureHls(Napi::Env env) const;

    Napi::Value size(const Napi::CallbackInfo& info);
    Napi::Value master(const Napi::CallbackInfo& info);
    Napi::Value media_m3u8(const Napi::CallbackInfo& info);
    Napi::Value ts(const Napi::CallbackInfo& info);
    Napi::Value subtitle_m3u8(const Napi::CallbackInfo& info);
    Napi::Value subtitle(const Napi::CallbackInfo& info);
    Napi::Value image_m3u8(const Napi::CallbackInfo& info);
    Napi::Value image_init(const Napi::CallbackInfo& info);
    Napi::Value image(const Napi::CallbackInfo& info);

    Napi::Value destroy(const Napi::CallbackInfo& info);
};
