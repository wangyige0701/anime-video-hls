#pragma once

extern "C" {
#include <libavutil/rational.h>
}

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct HlsSegment;

// hls.js 1.7 JPEG I-frame 图片轨道：复用视频分片的整数 PTS 边界，按请求生成单样本 fMP4。
// 本类只管理图片解码会话和结果缓存，不借用 Hls 的 TS context pool，也不改变媒体时间轴。
class HlsImageTrack {
public:
    using LogCallback = void (*)(void*, const std::string&, const std::string&);

    // segments 是构造时的视频分片快照，后续 playlist、图片 PTS 和 sample duration 都以它为准。
    HlsImageTrack(
        std::string input_path,
        std::string m3u8_name,
        int video_stream_index,
        AVRational video_time_base,
        std::vector<HlsSegment> segments,
        LogCallback log_callback,
        void* log_opaque
    );
    ~HlsImageTrack();

    HlsImageTrack(const HlsImageTrack&) = delete;
    HlsImageTrack& operator=(const HlsImageTrack&) = delete;

    // masterTag/playlist 只生成文本，不触发解码或创建图片工作线程。
    std::string masterTag() const;
    std::vector<uint8_t> playlist() const;

    // initSegment 线程安全地懒生成独立 fMP4 初始化段；segment 按分片索引懒生成媒体段。
    std::vector<uint8_t> initSegment();
    std::vector<uint8_t> segment(int index);

private:
    // 每个会话拥有独立 demuxer、decoder 和可选硬件设备，供一个图片任务独占使用。
    struct DecoderSession;

    // iterator 直接指向 LRU 链表节点，使缓存命中提升和淘汰都保持常数复杂度。
    struct CacheEntry {
        std::vector<uint8_t> data;
        std::list<int>::iterator lru_position;
    };

    std::unique_ptr<DecoderSession> createDecoderSession();
    std::unique_ptr<DecoderSession> acquireDecoderSession();
    void releaseDecoderSession(std::unique_ptr<DecoderSession> session);

    // 解码 start_pts 对应关键帧，生成受限大小 JPEG，并封装为一个 moof + mdat 图片分片。
    std::vector<uint8_t> generateSegment(int index, DecoderSession& session);
    std::vector<uint8_t> buildInitSegment();

    // 调用方持有 cache_mutex；插入前按总字节数淘汰最久未使用的完整 m4s。
    void insertCache(int index, std::vector<uint8_t> data);
    void log(const std::string& level, const std::string& message) const;

    std::string input_path;
    std::string m3u8_name;
    int video_stream_index = -1;
    AVRational video_time_base{};
    std::vector<HlsSegment> segments;
    LogCallback log_callback = nullptr;
    void* log_opaque = nullptr;

    static constexpr int output_width = 320;
    static constexpr int output_height = 180;

    // JPEG 先预留 MP4 box 开销，封装后仍以 max_segment_bytes 做最终硬限制。
    static constexpr size_t max_segment_bytes = 50 * 1024;
    static constexpr size_t max_jpeg_bytes = 46 * 1024;
    static constexpr size_t max_cache_bytes = 8 * 1024 * 1024;

    // 会话按图片线程并发按需创建并复用，池内会话当前没有任务占用。
    std::mutex decoder_mutex;
    std::vector<std::unique_ptr<DecoderSession>> decoder_pool;

    // 初始化段与输入无关且内容固定，仅生成一次；互斥锁避免首次并发请求重复封装。
    std::mutex init_mutex;
    std::vector<uint8_t> init_segment_cache;

    // generating 实现相同 index 的 single-flight；等待者在生成完成后从 cache 读取同一结果。
    std::mutex cache_mutex;
    std::condition_variable cache_cv;
    std::unordered_map<int, CacheEntry> cache;
    std::unordered_set<int> generating;
    std::list<int> lru;
    size_t cache_bytes = 0;
};
