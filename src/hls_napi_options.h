#pragma once

#include <hls_image_config.h>
#include <napi.h>

#include <string>

// Node 构造配置的原生表示。构造时先填入兼容默认值，解析器只覆盖 JS 明确提供的字段，
// 因而 options 缺省或省略单个属性时都能保持稳定的原有行为。
struct HlsNapiConstructorOptions {
    // Napi::Value 不能脱离 Env 表示 undefined；显式初始化后，未提供 onLog 可安全按非函数处理。
    explicit HlsNapiConstructorOptions(Napi::Env env) : on_log(env.Undefined()) {}

    // TS、playlist 与图片线程配置。
    int segment_min_duration = 2;
    int context_pool_size = 1;
    std::string media_m3u8_name = "media";
    std::string subtitle_m3u8_name = "subtitle";
    std::string image_m3u8_name = "image";
    int image_max_concurrency = 1;

    // 图片编码/缓存配置作为整体继续传给 HlsImageTrack；on_log 仅在 Node 主线程创建日志桥时使用。
    HlsImageConfig image;
    Napi::Value on_log;
};

// 解析 Hls 构造函数的第二个参数。成功时 result 包含完整默认值与覆盖值；失败时设置 JS
// TypeError 并返回 false，调用方必须立即停止构造，不能把半解析配置传入 Hls。
bool parseHlsConstructorOptions(
    Napi::Env env,
    const Napi::Value& value,
    HlsNapiConstructorOptions& result
);

// 读取 configure() 中不可缺省的有限正整数，先检查 int 范围，再检查 maximum（默认 64）的产品上限。
// 成功才可消费 result；失败设置 JS TypeError 并返回 false，不保证恢复已覆盖的 result。
bool readRequiredPositiveIntegerOption(
    Napi::Env env,
    const Napi::Object& options,
    const char* name,
    int& result,
    int maximum = 64
);
