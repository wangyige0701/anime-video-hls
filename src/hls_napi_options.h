#pragma once

#include <hls_image_config.h>
#include <napi.h>

#include <string>

struct HlsNapiConstructorOptions {
    explicit HlsNapiConstructorOptions(Napi::Env env) : on_log(env.Undefined()) {}

    int segment_min_duration = 2;
    int context_pool_size = 1;
    std::string media_m3u8_name = "media";
    std::string subtitle_m3u8_name = "subtitle";
    std::string image_m3u8_name = "image";
    int image_max_concurrency = 1;
    HlsImageConfig image;
    Napi::Value on_log;
};

bool parseHlsConstructorOptions(
    Napi::Env env,
    const Napi::Value& value,
    HlsNapiConstructorOptions& result
);

bool readRequiredPositiveIntegerOption(
    Napi::Env env,
    const Napi::Object& options,
    const char* name,
    int& result
);
