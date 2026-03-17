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

struct HlsSegment {
    int index;

    int64_t start_pts;
    int64_t end_pts;

    double start_time;
    double duration;
};

class Hls {
public:
    Hls(const std::string& input_path, int segment_duration = 4);
    ~Hls();

    // 禁止拷贝
    Hls(const Hls&) = delete;
    Hls& operator=(const Hls&) = delete;

    /**
     * 生成 m3u8 列表数据
     */
    std::vector<uint8_t> m3u8();

    /**
     * 生成 ts 切片数据，每次调用需要重新打开输入文件，防止多线程竞争
     * @param index 切片序号，从 0 开始
     */
    std::vector<uint8_t> ts(int index);

    int size() const { return segments.size(); }

private:
    std::string input_path;

    int video_stream_index = -1;
    AVRational video_time_base{};

    double duration = 0;/** 视频时长（秒） */

    std::vector<uint8_t> m3u8_cache = {};
    std::vector<HlsSegment> segments;

    // 解复用池
    std::vector<AVFormatContext*> ctx_pool;
    std::mutex ctx_pool_mutex;
    std::condition_variable pool_cv;
    int pool_size = 1;
    int current_pool_size = 0;
    bool shutting_down = false;

    /**
     * 生成指定序号的 ts 切片数据
     */
    std::vector<uint8_t> generateSegment(int index);

    void setupBitstreamFilter(AVCodecID codec_id, AVStream* stream, AVBSFContext*& bsf);

    AVFormatContext* acquireCtx();
    void releaseCtx(AVFormatContext* ctx);
};
