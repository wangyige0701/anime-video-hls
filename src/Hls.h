// Hls.h

#pragma once

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavcodec/bsf.h>
}

#include <string>
#include <vector>
#include <memory>
#include <functional>
#include <mutex>
#include <condition_variable>
#include <sstream>
#include <iomanip>
#include <deque>
#include <iostream>
#include <cmath>
#include <algorithm>
#include <unordered_map>

struct HlsSegment {
    int index = 0;

    // All segment boundaries use the video stream time_base.
    int64_t start_pts = AV_NOPTS_VALUE;
    int64_t end_pts = AV_NOPTS_VALUE;

    // Used only for m3u8/subtitle output, not as the media timeline source.
    double duration = 0.0;
};

struct SubtitleItem {
    double start_time;
    double end_time;
    std::string text;
};

struct SubtitleSegment {
    int index; /** 分片序号 */
    double start_time;/** 起始时间 */
    double duration;/** 时长 */

    std::vector<uint8_t> data; /** 字幕数据 */
};

struct SubtitleTrack {
    int stream_index;
    std::string language;
    std::string name;
    std::vector<SubtitleSegment> segments;
};

class Hls {
public:
    // 原生层日志回调：level 为 debug/info/warn/error，message 为具体文本。
    // 由 N-API 层决定如何把它转发给 Node，不让 Hls 直接依赖 JS 类型。
    using LogCallback = std::function<void(const std::string& level, const std::string& message)>;

    Hls(
        const std::string& input_path,
        int segment_duration = 4,
        std::string media_m3u8_name = "media",
        std::string subtitle_m3u8_name = "subtitle",
        LogCallback log_callback = nullptr,
        int context_pool_size = 1
    );
    ~Hls();

    // 禁止拷贝
    Hls(const Hls&) = delete;
    Hls& operator=(const Hls&) = delete;

    /**
     * 生成 m3u8 主文件数据
     */
    std::vector<uint8_t> master();

    /**
     * 生成 m3u8 列表数据
     */
    std::vector<uint8_t> media_m3u8();

    /**
     * 生成 ts 切片数据，每次调用需要重新打开输入文件，防止多线程竞争
     * @param index 切片序号，从 0 开始
     */
    std::vector<uint8_t> ts(int index);

    std::vector<uint8_t> subtitle_m3u8(int stream_index);

    std::vector<uint8_t> subtitle(int stream_index, int index);

    int size() const { return segments.size(); }

private:
    std::string media_m3u8_name = "media";
    std::string subtitle_m3u8_name = "subtitle";
    std::string input_path;
    // 可选日志回调；为空时 Hls 保持静默，不写控制台。
    LogCallback log_callback = nullptr;

    int video_stream_index = -1;
    AVRational video_time_base{};

    double duration = 0;/** 视频时长（秒） */

    std::vector<uint8_t> m3u8_cache = {}; /** 缓存的 m3u8 列表数据 */
    std::vector<HlsSegment> segments; /** 视频切片信息 */

    std::unordered_map<int, SubtitleTrack> subtitle_tracks; /** 字幕轨道信息 */

    // 解复用池
    std::vector<AVFormatContext*> ctx_pool;
    std::mutex ctx_pool_mutex;
    std::condition_variable pool_cv;
    std::condition_variable active_ts_cv;
    // 同一 Hls 实例最多同时打开的输入 AVFormatContext 数量。
    // 由 Node 的 options.contextPoolSize 传入；未配置时保持单 context 的原有行为。
    int pool_size = 1;
    int current_pool_size = 0;
    int active_ts_count = 0;
    bool shutting_down = false;

    /**
     * 生成指定序号的 ts 切片数据
     */
    std::vector<uint8_t> generateSegment(int index);

    // 根据视频编码选择是否需要 bsf；bsf 只改写压缩码流格式，不做转码。
    bool setupBitstreamFilter(AVCodecID codec_id, AVStream* stream, AVBSFContext*& bsf);

    std::string normalizeSubtitleText(AVSubtitleRect* rect);
    std::string parseAss(const std::string& ass);
    std::string createVTT(const SubtitleItem& item);
    std::string format_time(double t);
    void log(const std::string& level, const std::string& message) const;

    AVFormatContext* acquireCtx();
    void releaseCtx(AVFormatContext* ctx);
};
