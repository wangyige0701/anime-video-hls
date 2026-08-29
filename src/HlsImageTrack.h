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

class HlsImageTrack {
public:
    using LogCallback = void (*)(void*, const std::string&, const std::string&);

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

    std::string masterTag() const;
    std::vector<uint8_t> playlist() const;
    std::vector<uint8_t> initSegment();
    std::vector<uint8_t> segment(int index);

private:
    struct DecoderSession;
    struct CacheEntry {
        std::vector<uint8_t> data;
        std::list<int>::iterator lru_position;
    };

    std::unique_ptr<DecoderSession> createDecoderSession();
    std::unique_ptr<DecoderSession> acquireDecoderSession();
    void releaseDecoderSession(std::unique_ptr<DecoderSession> session);
    std::vector<uint8_t> generateSegment(int index, DecoderSession& session);
    std::vector<uint8_t> buildInitSegment();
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
    static constexpr size_t max_segment_bytes = 50 * 1024;
    static constexpr size_t max_jpeg_bytes = 46 * 1024;
    static constexpr size_t max_cache_bytes = 8 * 1024 * 1024;

    std::mutex decoder_mutex;
    std::vector<std::unique_ptr<DecoderSession>> decoder_pool;

    std::mutex init_mutex;
    std::vector<uint8_t> init_segment_cache;

    std::mutex cache_mutex;
    std::condition_variable cache_cv;
    std::unordered_map<int, CacheEntry> cache;
    std::unordered_set<int> generating;
    std::list<int> lru;
    size_t cache_bytes = 0;
};
