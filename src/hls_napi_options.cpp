#include <hls_napi_options.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>

namespace {

// 以下是产品级上限，不是默认值：时长单位为秒，池容量/并发为数量，图片大小为字节。
// 在 int/size_t 可表示范围内进一步限制资源配置，避免合法但过大的数字放大上下文、线程和缓存消耗。
// JPEG/分片上限只限制压缩结果，缓存上限只统计完整 m4s，不代表 decoder、原始帧或所有实例的总内存预算。
constexpr int kMaxSegmentMinDuration = 24 * 60 * 60;
constexpr int kMaxContextPoolSize = 64;
constexpr int kMaxImageConcurrency = 32;
constexpr size_t kMaxImageSegmentBytes = 16 * 1024 * 1024;
constexpr size_t kMaxImageJpegBytes = 16 * 1024 * 1024;
constexpr size_t kMaxImageCacheBytes = 512 * 1024 * 1024;
constexpr size_t kMaxPlaylistNameLength = 128;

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

// 读取可选的资源配置；字段缺省时保留调用方已经建立的合法默认值，不把 maximum 当作默认值。
// 先验证有限正整数及 int 转换范围，再检查产品上限；第二步失败时 result 可能已被覆盖，
// 因而设置 JS TypeError 并返回 false 后，调用方必须停止使用这份配置，不能继续创建原生资源。
bool readBoundedPositiveInteger(
    Napi::Env env,
    const Napi::Object& options,
    const char* name,
    int& result,
    int maximum
) {
    if (!readPositiveInteger(env, options, name, result, false)) {
        return false;
    }
    if (options.Has(name) && result > maximum) {
        return fail(env, "options." + std::string(name) + " exceeds the supported limit");
    }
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
// 先检查有限正整数及 int 范围，再限定为 2..65535 内的偶数（实际最大 65534），避免尺寸截断。
// 失败时设置 JS TypeError 并返回 false；result 可能已由前置读取覆盖，不能把失败结果传入轨道。
bool readImageDimension(
    Napi::Env env,
    const Napi::Object& options,
    const char* name,
    int& result
) {
    if (!readPositiveInteger(env, options, name, result, false)) {
        return false;
    }
    if (result < 2 || result % 2 != 0 || result > std::numeric_limits<uint16_t>::max()) {
        return fail(env, "options." + std::string(name) + " must be an even integer between 2 and 65535");
    }
    return true;
}

// 可选字符串不存在时保留默认文件名；显式提供时必须是字符串，读取后会覆盖 result。
// 三种 playlist 名称均启用 require_non_empty，同时检查非空、UTF-8 字节长度和安全字符，
// 因为下游会直接把名称拼入 M3U8 URI；失败设置 JS TypeError 并返回 false，不回滚已读取的值。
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
    if (require_non_empty && result.size() > kMaxPlaylistNameLength) {
        return fail(env, "options." + std::string(name) + " is too long");
    }
    if (require_non_empty) {
        // 引号、换行和路径分隔符不能进入 URI；按 unsigned char 分类，避免负 char 传给 isalnum。
        for (unsigned char c : result) {
            if (!(std::isalnum(c) || c == '-' || c == '_' || c == '.')) {
                return fail(env, "options." + std::string(name) + " contains an unsafe playlist name character");
            }
        }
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
// 本函数不打开媒体、不创建日志桥或工作线程；N-API 构造入口负责在成功后把图片配置传给 Hls。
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

    // 数量/字节数同时受表示范围和产品上限约束；字段省略时保留默认值，显式非法值不会被钳制。
    // 逐字段解析可能留下部分覆盖值，短路返回保证关系校验和后续资源创建不会消费这份失败配置。
    Napi::Object options = value.As<Napi::Object>();
    if (!readBoundedPositiveInteger(env, options, "segmentMinDuration", result.segment_min_duration, kMaxSegmentMinDuration) ||
        !readBoundedPositiveInteger(env, options, "contextPoolSize", result.context_pool_size, kMaxContextPoolSize) ||
        !readString(env, options, "mediaM3u8Name", result.media_m3u8_name, true) ||
        !readString(env, options, "subtitleM3u8Name", result.subtitle_m3u8_name, true) ||
        !readString(env, options, "imageM3u8Name", result.image_m3u8_name, true) ||
        !readBoundedPositiveInteger(env, options, "imageMaxConcurrency", result.image_max_concurrency, kMaxImageConcurrency) ||
        !readImageDimension(env, options, "imageOutputWidth", result.image.output_width) ||
        !readImageDimension(env, options, "imageOutputHeight", result.image.output_height) ||
        !readPositiveByteSize(env, options, "imageMaxSegmentBytes", result.image.max_segment_bytes, kMaxImageSegmentBytes) ||
        !readPositiveByteSize(
            env,
            options,
            "imageMaxJpegBytes",
            result.image.max_jpeg_bytes,
            kMaxImageJpegBytes
        ) ||
        !readPositiveByteSize(env, options, "imageMaxCacheBytes", result.image.max_cache_bytes, kMaxImageCacheBytes) ||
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
// maximum 是调用方提供的产品上限（声明默认 64），不是缺省配置；缺失、非整数或超限均报 JS TypeError。
// 超限检查前 result 可能已被覆盖，返回 false 时调用方必须跳过全局调度器更新。
bool readRequiredPositiveIntegerOption(
    Napi::Env env,
    const Napi::Object& options,
    const char* name,
    int& result,
    int maximum
) {
    if (!readPositiveInteger(env, options, name, result, true)) {
        return false;
    }
    if (result > maximum) {
        return fail(env, "options." + std::string(name) + " exceeds the supported limit");
    }
    return true;
}
