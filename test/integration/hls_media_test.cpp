// hls_media_test.cpp
//
// 集成测试：用 fixtures/ 下的小样本 mkv 走完整的 generateSegment 链路，
// 校验分片输出——视频 dts 严格递增、muxer 不拒包、每个分片都能正常解码。
// 不放完整视频：样本由 test/fixtures/generate-fixtures.mjs 现场生成（open GOP / closed GOP）。

#include <Hls.h>
#include <FFmpegLog.h>

#include <gtest/gtest.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr int kIoBufferSize = 4096;
// 一个分片允许的未解码帧上限：open GOP 分片以 CRA 起始，紧随其后的 RASL 前导帧
// 引用上一个 GOP 的参考帧，独立解码时这些帧不在分片内，必然解不出来。
// 这属于 open GOP 的结构限制，不代表生成失败，因此按比例留余量。
constexpr double kMinDecodeRatio = 0.9;

// 收集 Hls 日志；generateSegment 在 builder 线程里写，用互斥量保护。
struct LogSink {
    std::mutex mutex;
    std::vector<std::string> lines;

    size_t mark() {
        std::lock_guard<std::mutex> lock(mutex);
        return lines.size();
    }

    std::vector<std::string> since(size_t offset) {
        std::lock_guard<std::mutex> lock(mutex);
        if (offset >= lines.size()) {
            return {};
        }
        return std::vector<std::string>(lines.begin() + static_cast<long>(offset), lines.end());
    }

    void push(const std::string& level, const std::string& message) {
        std::lock_guard<std::mutex> lock(mutex);
        lines.push_back(level + " " + message);
    }
};

struct MemoryReader {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;
};

int readPacket(void* opaque, uint8_t* buffer, int buffer_size) {
    auto* reader = static_cast<MemoryReader*>(opaque);
    if (reader->pos >= reader->size) {
        return AVERROR_EOF;
    }
    const size_t count = std::min<size_t>(
        static_cast<size_t>(buffer_size),
        reader->size - reader->pos
    );
    std::memcpy(buffer, reader->data + reader->pos, count);
    reader->pos += count;
    return static_cast<int>(count);
}

int64_t seekPacket(void* opaque, int64_t offset, int whence) {
    auto* reader = static_cast<MemoryReader*>(opaque);
    const int64_t size = static_cast<int64_t>(reader->size);
    if (whence == AVSEEK_SIZE) {
        return size;
    }

    whence &= ~AVSEEK_FORCE;
    int64_t target = offset;
    if (whence == SEEK_CUR) {
        target = static_cast<int64_t>(reader->pos) + offset;
    } else if (whence == SEEK_END) {
        target = size + offset;
    }

    target = std::clamp<int64_t>(target, 0, size);
    reader->pos = static_cast<size_t>(target);
    return target;
}

struct TsAnalysis {
    int video_packets = 0;
    int decoded_frames = 0;
    bool dts_strictly_increasing = true;
    bool first_dts_valid = false;
};

// 从内存 TS 解复用视频包并逐包送解码器，统计包数、解码帧数和 dts 单调性。
bool analyzeTs(const std::vector<uint8_t>& data, TsAnalysis& analysis, std::string& error) {
    AVFormatContext* format_ctx = avformat_alloc_context();
    if (!format_ctx) {
        error = "alloc format context failed";
        return false;
    }

    MemoryReader reader{data.data(), data.size(), 0};
    AVIOContext* avio = avio_alloc_context(
        static_cast<unsigned char*>(av_malloc(kIoBufferSize)),
        kIoBufferSize,
        0,
        &reader,
        readPacket,
        nullptr,
        seekPacket
    );
    if (!avio) {
        avformat_free_context(format_ctx);
        error = "alloc avio context failed";
        return false;
    }
    format_ctx->pb = avio;
    format_ctx->flags |= AVFMT_FLAG_CUSTOM_IO;

    if (avformat_open_input(&format_ctx, "memory.ts", nullptr, nullptr) < 0) {
        error = "open generated ts failed";
        return false;
    }
    if (avformat_find_stream_info(format_ctx, nullptr) < 0) {
        avformat_close_input(&format_ctx);
        error = "find stream info of generated ts failed";
        return false;
    }

    const int video_index = av_find_best_stream(format_ctx, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (video_index < 0) {
        avformat_close_input(&format_ctx);
        error = "generated ts has no video stream";
        return false;
    }

    const AVCodec* codec = avcodec_find_decoder(format_ctx->streams[video_index]->codecpar->codec_id);
    AVCodecContext* decoder = nullptr;
    if (codec) {
        decoder = avcodec_alloc_context3(codec);
    }
    if (!decoder || avcodec_parameters_to_context(decoder, format_ctx->streams[video_index]->codecpar) < 0 ||
        avcodec_open2(decoder, codec, nullptr) < 0) {
        avcodec_free_context(&decoder);
        avformat_close_input(&format_ctx);
        error = "open decoder for generated ts failed";
        return false;
    }

    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    if (!packet || !frame) {
        av_packet_free(&packet);
        av_frame_free(&frame);
        avcodec_free_context(&decoder);
        avformat_close_input(&format_ctx);
        error = "alloc packet/frame failed";
        return false;
    }

    int64_t previous_dts = AV_NOPTS_VALUE;
    while (av_read_frame(format_ctx, packet) >= 0) {
        if (packet->stream_index == video_index) {
            analysis.video_packets++;
            if (packet->dts == AV_NOPTS_VALUE) {
                analysis.dts_strictly_increasing = false;
            } else {
                if (analysis.first_dts_valid && packet->dts <= previous_dts) {
                    analysis.dts_strictly_increasing = false;
                }
                previous_dts = packet->dts;
                analysis.first_dts_valid = true;
            }

            if (avcodec_send_packet(decoder, packet) >= 0) {
                while (avcodec_receive_frame(decoder, frame) >= 0) {
                    analysis.decoded_frames++;
                }
            }
        }
        av_packet_unref(packet);
    }

    if (avcodec_send_packet(decoder, nullptr) >= 0) {
        while (avcodec_receive_frame(decoder, frame) >= 0) {
            analysis.decoded_frames++;
        }
    }

    av_packet_free(&packet);
    av_frame_free(&frame);
    avcodec_free_context(&decoder);
    avformat_close_input(&format_ctx);
    return true;
}

std::vector<std::string> listFixtures() {
    std::vector<std::string> fixtures;
    std::error_code error;
    const std::filesystem::path dir(HLS_TEST_FIXTURE_DIR);
    if (!std::filesystem::is_directory(dir, error)) {
        return fixtures;
    }
    for (const auto& entry : std::filesystem::directory_iterator(dir, error)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".mkv") {
            continue;
        }
        fixtures.push_back(entry.path().string());
    }
    std::sort(fixtures.begin(), fixtures.end());
    return fixtures;
}

}  // namespace

TEST(HlsMedia, GeneratedSegmentsHaveMonotonicDtsAndDecode) {
    const std::vector<std::string> fixtures = listFixtures();
    if (fixtures.empty()) {
        GTEST_SKIP() << "no fixture in " << HLS_TEST_FIXTURE_DIR
                     << "; run `npm run test:fixtures` first";
    }

    // 安装项目自己的 FFmpeg 日志回调，让 muxer 的告警/错误落到 LogSink 里，
    // 断言才能看见 "non monotonically increasing dts" 这类拒包原因。
    initFFmpegLogging();

    for (const std::string& path : fixtures) {
        SCOPED_TRACE(path);
        LogSink sink;
        Hls hls(
            path,
            4,
            "media",
            "subtitle",
            [&sink](const std::string& level, const std::string& message) {
                sink.push(level, message);
            },
            1
        );

        ASSERT_GT(hls.size(), 0);
        int total_packets = 0;
        int total_frames = 0;

        for (int index = 0; index < hls.size(); ++index) {
            const size_t log_mark = sink.mark();
            const std::vector<uint8_t> segment = hls.ts(index);
            const std::vector<std::string> segment_logs = sink.since(log_mark);

            ASSERT_FALSE(segment.empty()) << "segment " << index << " is empty";

            for (const std::string& line : segment_logs) {
                EXPECT_EQ(line.find("non monotonically increasing"), std::string::npos)
                    << "segment " << index << " log: " << line;
                EXPECT_EQ(line.find("Timestamps are unset"), std::string::npos)
                    << "segment " << index << " log: " << line;
                EXPECT_EQ(line.find("Write video packet failed"), std::string::npos)
                    << "segment " << index << " log: " << line;
            }

            TsAnalysis analysis;
            std::string error;
            ASSERT_TRUE(analyzeTs(segment, analysis, error)) << error;
            ASSERT_GT(analysis.video_packets, 0) << "segment " << index << " has no video packet";
            EXPECT_TRUE(analysis.dts_strictly_increasing)
                << "segment " << index << " has non-increasing dts";

            // 丢一个参考帧就会让整个 GOP 解不出来，帧数比例是最直接的回归指标。
            const double ratio =
                static_cast<double>(analysis.decoded_frames) / analysis.video_packets;
            EXPECT_GE(ratio, kMinDecodeRatio)
                << "segment " << index << " decoded " << analysis.decoded_frames << "/"
                << analysis.video_packets << " frames";

            total_packets += analysis.video_packets;
            total_frames += analysis.decoded_frames;
        }

        EXPECT_GT(total_packets, 0);
        EXPECT_GE(static_cast<double>(total_frames) / total_packets, kMinDecodeRatio)
            << "fixture " << path << " decoded " << total_frames << "/" << total_packets;
    }
}

// 并发调用 ts() 后正常析构：验证活跃分片计数的登记与归还始终配对。
// 池大小设为 2 而线程数为 4，强制部分线程在 acquireCtx 上排队，覆盖等待路径。
// 若任何一条出口漏减计数，Hls 析构会卡在 active_ts_cv 上，由 ctest 的 TIMEOUT 判为失败。
TEST(HlsMedia, ConcurrentTsKeepsActiveCountBalanced) {
    const std::vector<std::string> fixtures = listFixtures();
    if (fixtures.empty()) {
        GTEST_SKIP() << "no fixture in " << HLS_TEST_FIXTURE_DIR
                     << "; run `npm run test:fixtures` first";
    }

    initFFmpegLogging();
    LogSink sink;

    {
        Hls hls(
            fixtures.front(),
            4,
            "media",
            "subtitle",
            [&sink](const std::string& level, const std::string& message) {
                sink.push(level, message);
            },
            2
        );

        ASSERT_GT(hls.size(), 1);
        const int segment_count = hls.size();
        constexpr int kThreads = 4;

        std::atomic<int> empty_results{0};
        std::vector<std::thread> workers;
        workers.reserve(kThreads);
        for (int thread_index = 0; thread_index < kThreads; ++thread_index) {
            workers.emplace_back([&hls, &empty_results, segment_count, thread_index] {
                // 每个线程从不同索引起步，让请求在时间轴上错开，覆盖池的借还交错。
                for (int round = 0; round < 2; ++round) {
                    for (int offset = 0; offset < segment_count; ++offset) {
                        const int index = (thread_index + offset + round) % segment_count;
                        if (hls.ts(index).empty()) {
                            ++empty_results;
                        }
                    }
                }
            });
        }
        for (std::thread& worker : workers) {
            worker.join();
        }

        EXPECT_EQ(empty_results.load(), 0);
        // 全部线程结束后池和计数都应回到可用状态，再取一次仍能正常产出。
        EXPECT_FALSE(hls.ts(0).empty());
    }
}
