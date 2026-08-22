#pragma once

#include <functional>
#include <string>

// FFmpeg 日志统一转发到当前 Hls 实例的项目日志回调。
using FFmpegLogSink = std::function<void(const std::string& level, const std::string& message)>;

/**
 * 初始化全局 FFmpeg 日志回调。
 *
 * FFmpeg 的 callback 是进程级设置，因此由 addon 加载阶段调用一次。
 */
void initFFmpegLogging();

/**
 * 将当前线程中的 FFmpeg 日志绑定到一个 Hls 日志回调。
 *
 * FFmpeg 的 AVFormatContext 可能同时被多个 Hls worker 使用；使用线程作用域
 * 可以避免全局保存某一个实例的回调，导致并发实例之间串日志。
 */
class FFmpegLogScope {
public:
    explicit FFmpegLogScope(const FFmpegLogSink& sink);
    ~FFmpegLogScope();

    FFmpegLogScope(const FFmpegLogScope&) = delete;
    FFmpegLogScope& operator=(const FFmpegLogScope&) = delete;

private:
    FFmpegLogSink* previous_sink;
    FFmpegLogSink sink;
};
