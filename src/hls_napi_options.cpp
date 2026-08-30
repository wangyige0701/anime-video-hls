#include <hls_napi_options.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>

namespace {

// 所有解析失败统一设置待抛给 JavaScript 的 TypeError，并用 false 驱动上层立即短路。
// ThrowAsJavaScriptException 不代替 C++ 控制流，因此调用方不能忽略返回值继续使用 result。
bool fail(Napi::Env env, const std::string& message) {
    Napi::TypeError::New(env, message).ThrowAsJavaScriptException();
    return false;
}

// 读取能无损落入 C++ int 的正整数。可选字段不存在时保留 result 中的默认值；required=true
// 时缺失同样视为错误。先按 double 检查有限值和整数性，避免 N-API 转换时静默截断小数或溢出。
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

// 读取以字节为单位的正整数上限。除 JavaScript MAX_SAFE_INTEGER 和 size_t 范围外，调用方还可
// 通过 supported_maximum 收紧下游接口边界，例如 JPEG packet 长度最终必须能传给 FFmpeg 的 int 参数。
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

// 图片画布使用 YUV420P，宽高必须为偶数；fMP4 VisualSampleEntry 的宽高字段为 16 位。
// 即使 JS 未提供该字段也检查结构体默认值，确保任何进入图片轨道的配置都满足同一不变量。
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

// 可选字符串不存在时保留默认文件名；一旦显式提供就必须是字符串。
// require_non_empty 用于 imageM3u8Name，防止生成空 URI 和仅含后缀的初始化段名称。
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

// onLog 只在 Node 主线程读取并保存为 Napi::Value；这里不创建 ThreadSafeFunction，
// 跨线程日志桥仍由 HlsNapi 在所有参数验证成功后统一建立。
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

// 完整处理链路为：默认配置 -> 逐字段覆盖与类型/范围校验 -> 字段关系校验。
// 任一读取失败都会保留 JS pending exception 并停止后续读取；只有全部成功后 result 才能交给 Hls。
bool parseHlsConstructorOptions(
    Napi::Env env,
    const Napi::Value& value,
    HlsNapiConstructorOptions& result
) {
    // 整个 options 缺省时直接采用结构体内已知合法且字段关系一致的默认值。
    if (value.IsUndefined()) {
        return true;
    }
    // 显式传入 null 或其他非对象基础类型不能承载命名配置项。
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

    // 缓存必须能容纳任一合法图片分片，否则等待同一 index 的请求无法从 LRU 读取首个生成结果，
    // 会破坏 HlsImageTrack::segment() 对相同 index 的 single-flight 预期。
    if (result.image.max_cache_bytes < result.image.max_segment_bytes) {
        return fail(env, "options.imageMaxCacheBytes must be greater than or equal to options.imageMaxSegmentBytes");
    }
    // JPEG 是 fMP4 分片的一部分，payload 上限高于完整分片上限没有可实现的成功区间；
    // 默认值还会额外预留 4KiB，调用方自定义时仍由封装后的最终检查兜底。
    if (result.image.max_jpeg_bytes > result.image.max_segment_bytes) {
        return fail(env, "options.imageMaxJpegBytes must be less than or equal to options.imageMaxSegmentBytes");
    }
    return true;
}

// Hls.configure() 当前只有必填的全局 TS 并发数；保留独立入口可以让静态配置和构造配置
// 共享正整数规则，同时不让 configure() 依赖整套 HlsNapiConstructorOptions。
bool readRequiredPositiveIntegerOption(
    Napi::Env env,
    const Napi::Object& options,
    const char* name,
    int& result
) {
    return readPositiveInteger(env, options, name, result, true);
}
