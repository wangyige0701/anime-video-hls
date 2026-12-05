// Hls.h

#pragma once

#include <hls_image_config.h>
#include <HlsImageTrack.h>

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

    // 所有分片边界均以视频流的时间基表示。
    int64_t start_pts = AV_NOPTS_VALUE;
    int64_t end_pts = AV_NOPTS_VALUE;

    // 仅用于 m3u8 和字幕输出，不作为媒体时间轴基准。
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

    // image_config 由 N-API 层完成校验；Hls 只在视频分片边界确定后将其透传给图片轨道。
    explicit Hls(
        const std::string& input_path,
        int segment_duration = 4,
        std::string media_m3u8_name = "media",
        std::string subtitle_m3u8_name = "subtitle",
        LogCallback log_callback = nullptr,
        int context_pool_size = 1,
        std::string image_m3u8_name = "image",
        HlsImageConfig image_config = {}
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

    std::vector<uint8_t> image_m3u8();

    std::vector<uint8_t> image_init();

    HlsImageTrack::ImageBuffer image(int index);

    int size() const { return segments.size(); }

private:
    std::string media_m3u8_name = "media";
    std::string subtitle_m3u8_name = "subtitle";
    std::string input_path;
    // 可选日志回调；为空时 Hls 保持静默，不写控制台。
    LogCallback log_callback = nullptr;

    int video_stream_index = -1;
    AVRational video_time_base{};
    // 构造阶段扫描到的最大 pts-dts 差（视频 time_base 的 tick），即该媒体实际出现的
    // 最大解码重排跨度；它不是 B 帧数量，也不能当成秒数直接使用。
    // 只用于分片起点缺失 dts 时的保守定位，不影响分片边界和正常时间戳。
    int64_t video_reorder_span = 0;

    double duration = 0;/** 视频时长（秒） */

    std::vector<uint8_t> m3u8_cache = {}; /** 缓存的 m3u8 列表数据 */
    std::vector<HlsSegment> segments; /** 视频切片信息 */

    std::unordered_map<int, SubtitleTrack> subtitle_tracks; /** 字幕轨道信息 */
    std::unique_ptr<HlsImageTrack> image_track; /** 独立的 JPEG I-frame 预览图轨道 */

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
    static void imageLog(void* opaque, const std::string& level, const std::string& message);

    AVFormatContext* acquireCtx();
    void releaseCtx(AVFormatContext* ctx);

    // 活跃分片计数守卫：构造即登记，析构即归还。
    //
    // 手写 try/catch 配对时，任何新增的提前 return 都会漏减计数，而症状是 ~Hls()
    // 永远等不到 active_ts_count == 0（进程退不出去），很难定位。
    // 用守卫后，正常返回、提前返回和异常展开都由析构统一归还。
    //
    // 关停期间不登记计数：isActive() 为 false 表示本次调用应直接返回空数据。
    class ActiveTsGuard {
    public:
        explicit ActiveTsGuard(Hls& owner);
        ~ActiveTsGuard();

        ActiveTsGuard(const ActiveTsGuard&) = delete;
        ActiveTsGuard& operator=(const ActiveTsGuard&) = delete;

        bool isActive() const { return active; }

    private:
        Hls& owner;
        bool active = false;
    };
};
