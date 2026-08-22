#include "FFmpegLog.h"

#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <utility>

extern "C" {
#include <libavutil/log.h>
}

namespace {

// FFmpeg callback 是全局的；当前 sink 使用 thread_local 保持不同 Hls worker 的日志隔离。
thread_local FFmpegLogSink* active_sink = nullptr;

void ffmpegLogCallback(void* ptr, int level, const char* fmt, va_list vl) {
    (void) ptr;

    // 没有处于 Hls 操作作用域时不回退到 FFmpeg 默认 stderr 输出，保持日志出口统一。
    if (!active_sink || !(*active_sink) || !fmt) {
        return;
    }

    // 只处理当前 FFmpeg 全局日志等级允许的消息。
    if (level > av_log_get_level()) {
        return;
    }

    char buffer[4096] = {};
    std::vsnprintf(buffer, sizeof(buffer), fmt, vl);
    std::string message(buffer);

    // FFmpeg 消息通常自带换行，去掉末尾换行后再交给项目 Logger。
    while (!message.empty() &&
           (message.back() == '\n' || message.back() == '\r')) {
        message.pop_back();
    }

    if (message.empty()) {
        return;
    }

    std::string project_level;
    if (level <= AV_LOG_ERROR) {
        project_level = "error";
    } else if (level <= AV_LOG_WARNING) {
        project_level = "warn";
    } else if (level <= AV_LOG_INFO) {
        project_level = "info";
    } else {
        project_level = "debug";
    }

    // C 风格的 FFmpeg callback 不允许异常穿过调用栈，避免破坏 demux/remux 流程。
    try {
        (*active_sink)(project_level, "[FFmpeg] " + message);
    } catch (...) {
        // 日志转发失败不能影响媒体处理。
    }
}

}

void initFFmpegLogging() {
    static std::once_flag init_once;
    std::call_once(init_once, [] {
        // 生产环境保留 error/warning；项目自身的 debug/info 日志仍由 Hls.log 控制。
        av_log_set_level(AV_LOG_WARNING);
        av_log_set_callback(ffmpegLogCallback);
    });
}

FFmpegLogScope::FFmpegLogScope(const FFmpegLogSink& sink)
    : previous_sink(active_sink), sink(sink) {
    active_sink = &this->sink;
}

FFmpegLogScope::~FFmpegLogScope() {
    // 恢复外层作用域，支持未来嵌套调用而不串接日志目标。
    active_sink = previous_sink;
}
