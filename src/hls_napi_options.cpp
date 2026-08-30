#include <hls_napi_options.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>

namespace {

bool fail(Napi::Env env, const std::string& message) {
    Napi::TypeError::New(env, message).ThrowAsJavaScriptException();
    return false;
}

bool readPositiveInteger(
    Napi::Env env,
    const Napi::Object& options,
    const char* name,
    int& result,
    bool required
) {
    if (!options.Has(name)) {
        return required
            ? fail(env, "Expected options." + std::string(name))
            : true;
    }

    Napi::Value option = options.Get(name);
    if (!option.IsNumber()) {
        return fail(env, "Expected a number for options." + std::string(name));
    }
    double value = option.As<Napi::Number>().DoubleValue();
    if (!std::isfinite(value) || std::floor(value) != value ||
        value < 1 || value > std::numeric_limits<int>::max()) {
        return fail(env, "options." + std::string(name) + " must be a positive integer");
    }
    result = static_cast<int>(value);
    return true;
}

bool readPositiveByteSize(
    Napi::Env env,
    const Napi::Object& options,
    const char* name,
    size_t& result,
    size_t supported_maximum = std::numeric_limits<size_t>::max()
) {
    if (!options.Has(name)) {
        return true;
    }

    Napi::Value option = options.Get(name);
    if (!option.IsNumber()) {
        return fail(env, "Expected a number for options." + std::string(name));
    }
    double value = option.As<Napi::Number>().DoubleValue();
    constexpr double max_safe_integer = 9007199254740991.0;
    double maximum = std::min(max_safe_integer, static_cast<double>(supported_maximum));
    if (!std::isfinite(value) || std::floor(value) != value || value < 1 || value > maximum) {
        return fail(env, "options." + std::string(name) + " must be a positive integer within the supported range");
    }
    result = static_cast<size_t>(value);
    return true;
}

bool readImageDimension(
    Napi::Env env,
    const Napi::Object& options,
    const char* name,
    int& result
) {
    if (!readPositiveInteger(env, options, name, result, false)) {
        return false;
    }
    if (result % 2 != 0 || result > std::numeric_limits<uint16_t>::max()) {
        return fail(env, "options." + std::string(name) + " must be an even integer between 2 and 65535");
    }
    return true;
}

bool readString(
    Napi::Env env,
    const Napi::Object& options,
    const char* name,
    std::string& result,
    bool require_non_empty = false
) {
    if (!options.Has(name)) {
        return true;
    }

    Napi::Value option = options.Get(name);
    if (!option.IsString()) {
        return fail(env, "Expected a string for options." + std::string(name));
    }
    result = option.As<Napi::String>().Utf8Value();
    if (require_non_empty && result.empty()) {
        return fail(env, "options." + std::string(name) + " must not be empty");
    }
    return true;
}

bool readLogCallback(Napi::Env env, const Napi::Object& options, Napi::Value& result) {
    if (!options.Has("onLog")) {
        return true;
    }
    Napi::Value option = options.Get("onLog");
    if (!option.IsFunction()) {
        return fail(env, "Expected a function for options.onLog");
    }
    result = option;
    return true;
}

} // namespace

bool parseHlsConstructorOptions(
    Napi::Env env,
    const Napi::Value& value,
    HlsNapiConstructorOptions& result
) {
    if (value.IsUndefined()) {
        return true;
    }
    if (!value.IsObject()) {
        return fail(env, "Expected an object for options");
    }

    Napi::Object options = value.As<Napi::Object>();
    if (!readPositiveInteger(env, options, "segmentMinDuration", result.segment_min_duration, false) ||
        !readPositiveInteger(env, options, "contextPoolSize", result.context_pool_size, false) ||
        !readString(env, options, "mediaM3u8Name", result.media_m3u8_name) ||
        !readString(env, options, "subtitleM3u8Name", result.subtitle_m3u8_name) ||
        !readString(env, options, "imageM3u8Name", result.image_m3u8_name, true) ||
        !readPositiveInteger(env, options, "imageMaxConcurrency", result.image_max_concurrency, false) ||
        !readImageDimension(env, options, "imageOutputWidth", result.image.output_width) ||
        !readImageDimension(env, options, "imageOutputHeight", result.image.output_height) ||
        !readPositiveByteSize(env, options, "imageMaxSegmentBytes", result.image.max_segment_bytes) ||
        !readPositiveByteSize(
            env,
            options,
            "imageMaxJpegBytes",
            result.image.max_jpeg_bytes,
            std::numeric_limits<int>::max()
        ) ||
        !readPositiveByteSize(env, options, "imageMaxCacheBytes", result.image.max_cache_bytes) ||
        !readLogCallback(env, options, result.on_log)) {
        return false;
    }

    // 缓存必须能容纳任一合法图片分片，否则等待同一 index 的请求无法复用首个生成结果。
    if (result.image.max_cache_bytes < result.image.max_segment_bytes) {
        return fail(env, "options.imageMaxCacheBytes must be greater than or equal to options.imageMaxSegmentBytes");
    }
    if (result.image.max_jpeg_bytes > result.image.max_segment_bytes) {
        return fail(env, "options.imageMaxJpegBytes must be less than or equal to options.imageMaxSegmentBytes");
    }
    return true;
}

bool readRequiredPositiveIntegerOption(
    Napi::Env env,
    const Napi::Object& options,
    const char* name,
    int& result
) {
    return readPositiveInteger(env, options, name, result, true);
}
