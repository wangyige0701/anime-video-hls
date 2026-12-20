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
    // 记录视频首/末解码时间戳（直方图 90kHz），用于验证相邻分片的视频解码时间线连续。
    int64_t first_video_dts = AV_NOPTS_VALUE;
    int64_t last_video_dts = AV_NOPTS_VALUE;
    // 音频轨道信息：用于验证 FLAC 等非白名单音频被实时转成可解码的 AAC。
    bool has_audio = false;
    AVCodecID audio_codec = AV_CODEC_ID_NONE;
    int audio_sample_rate = 0;
    int audio_channels = 0;
    int audio_packets = 0;
    int decoded_audio_frames = 0;
    int64_t first_audio_pts = AV_NOPTS_VALUE;
};

// 从内存 TS 解复用音视频包并逐包送解码器，统计包数、解码帧数、dts 单调性与音轨信息。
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

    // 音频解码器可选：没有音轨的样本（或只关心视频的旧用例）不因缺少音轨失败。
    const int audio_index = av_find_best_stream(format_ctx, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    AVCodecContext* audio_decoder = nullptr;
    if (audio_index >= 0) {
        AVCodecParameters* audio_par = format_ctx->streams[audio_index]->codecpar;
        analysis.has_audio = true;
        analysis.audio_codec = audio_par->codec_id;
        analysis.audio_sample_rate = audio_par->sample_rate;
        analysis.audio_channels = audio_par->ch_layout.nb_channels;
        const AVCodec* audio_codec = avcodec_find_decoder(audio_par->codec_id);
        if (audio_codec) {
            audio_decoder = avcodec_alloc_context3(audio_codec);
        }
        if (!audio_decoder ||
            avcodec_parameters_to_context(audio_decoder, audio_par) < 0 ||
            avcodec_open2(audio_decoder, audio_codec, nullptr) < 0) {
            avcodec_free_context(&audio_decoder);
            audio_decoder = nullptr;
            error = "open audio decoder for generated ts failed";
        }
    }

    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    if (!packet || !frame) {
        av_packet_free(&packet);
        av_frame_free(&frame);
        avcodec_free_context(&audio_decoder);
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
                if (analysis.first_video_dts == AV_NOPTS_VALUE) {
                    analysis.first_video_dts = packet->dts;
                }
                analysis.last_video_dts = packet->dts;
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
        } else if (audio_decoder && packet->stream_index == audio_index) {
            analysis.audio_packets++;
            if (packet->pts != AV_NOPTS_VALUE && analysis.first_audio_pts == AV_NOPTS_VALUE) {
                analysis.first_audio_pts = packet->pts;
            }
            if (avcodec_send_packet(audio_decoder, packet) >= 0) {
                while (avcodec_receive_frame(audio_decoder, frame) >= 0) {
                    analysis.decoded_audio_frames++;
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
    if (audio_decoder) {
        if (avcodec_send_packet(audio_decoder, nullptr) >= 0) {
            while (avcodec_receive_frame(audio_decoder, frame) >= 0) {
                analysis.decoded_audio_frames++;
            }
        }
    }

    av_packet_free(&packet);
    av_frame_free(&frame);
    avcodec_free_context(&audio_decoder);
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
        int64_t previous_last_video_dts = AV_NOPTS_VALUE;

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

            // 相邻分片不能出现解码时间线重叠：修复前 seek 后首部缺失 dts 被猜得过早，
            // 新分片首帧 dts 会比上一段末帧更早，hls.js 因而平移样本并触发 Chrome 丢帧。
            if (previous_last_video_dts != AV_NOPTS_VALUE) {
                ASSERT_NE(analysis.first_video_dts, AV_NOPTS_VALUE);
                EXPECT_GT(analysis.first_video_dts, previous_last_video_dts)
                    << "segment " << index << " overlaps previous decode timeline";
                EXPECT_LE(analysis.first_video_dts - previous_last_video_dts, 90000 / 5)
                    << "segment " << index << " has an unexpectedly large decode-time gap";
            }
            previous_last_video_dts = analysis.last_video_dts;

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

TEST(HlsMedia, PlaylistsAndImageTrackExposeExpectedContract) {
    const std::vector<std::string> fixtures = listFixtures();
    if (fixtures.empty()) {
        GTEST_SKIP() << "no fixture in " << HLS_TEST_FIXTURE_DIR
                     << "; run `npm run test:fixtures` first";
    }

    initFFmpegLogging();
    LogSink sink;
    Hls hls(
        fixtures.front(),
        4,
        "media",
        "subtitle",
        [&sink](const std::string& level, const std::string& message) {
            sink.push(level, message);
        },
        1
    );

    const auto toString = [](const std::vector<uint8_t>& bytes) {
        return std::string(bytes.begin(), bytes.end());
    };

    const std::string media = toString(hls.media_m3u8());
    EXPECT_EQ(media.rfind("#EXTM3U\n#EXT-X-VERSION:3\n", 0), 0u);
    EXPECT_NE(media.find("#EXT-X-TARGETDURATION:"), std::string::npos);
    EXPECT_NE(media.find("#EXT-X-PLAYLIST-TYPE:VOD"), std::string::npos);
    EXPECT_NE(media.find("#EXT-X-ENDLIST"), std::string::npos);
    // 每个分片一行 .ts 和一条 EXTINF，且缓存后的重复读取内容一致。
    size_t ts_lines = 0;
    size_t extinf_lines = 0;
    for (size_t pos = media.find(".ts\n"); pos != std::string::npos; pos = media.find(".ts\n", pos + 4)) {
        ++ts_lines;
    }
    for (size_t pos = media.find("#EXTINF:"); pos != std::string::npos; pos = media.find("#EXTINF:", pos + 8)) {
        ++extinf_lines;
    }
    EXPECT_EQ(ts_lines, static_cast<size_t>(hls.size()));
    EXPECT_EQ(extinf_lines, static_cast<size_t>(hls.size()));
    for (int index = 0; index < hls.size(); ++index) {
        EXPECT_NE(media.find(std::to_string(index) + ".ts\n"), std::string::npos)
            << "missing segment " << index;
    }
    EXPECT_EQ(hls.media_m3u8(), hls.media_m3u8());

    const std::string master = toString(hls.master());
    EXPECT_EQ(master.rfind("#EXTM3U\n", 0), 0u);
    EXPECT_NE(master.find("#EXT-X-I-FRAME-STREAM-INF:BANDWIDTH=200000"), std::string::npos);
    EXPECT_NE(master.find("CODECS=\"mjpg\""), std::string::npos);
    EXPECT_NE(master.find("RESOLUTION=320x180"), std::string::npos);
    EXPECT_NE(master.find("URI=\"image.m3u8\""), std::string::npos);
    EXPECT_NE(master.find("#EXT-X-STREAM-INF:BANDWIDTH=1000000"), std::string::npos);
    EXPECT_NE(master.find("media.m3u8"), std::string::npos);

    const std::string image_playlist = toString(hls.image_m3u8());
    EXPECT_NE(image_playlist.find("#EXT-X-I-FRAMES-ONLY"), std::string::npos);
    EXPECT_NE(image_playlist.find("#EXT-X-MAP:URI=\"image_init.mp4\""), std::string::npos);
    EXPECT_NE(image_playlist.find("image_init.mp4"), std::string::npos);
    for (int index = 0; index < hls.size(); ++index) {
        EXPECT_NE(image_playlist.find(std::to_string(index) + ".m4s\n"), std::string::npos);
    }

    const std::vector<uint8_t> image_init = hls.image_init();
    ASSERT_GT(image_init.size(), 8u);
    const std::string init_boxes(image_init.begin(), image_init.end());
    EXPECT_NE(init_boxes.find("ftyp"), std::string::npos);
    EXPECT_NE(init_boxes.find("moov"), std::string::npos);
    EXPECT_EQ(hls.image_init(), image_init);

    // 越界索引必须明确返回空数据，不能访问无效分片或字幕流。
    EXPECT_TRUE(hls.ts(-1).empty());
    EXPECT_TRUE(hls.ts(hls.size()).empty());
    EXPECT_TRUE(hls.subtitle_m3u8(999).empty());
    EXPECT_TRUE(hls.subtitle(999, 0).empty());
    EXPECT_TRUE(hls.subtitle(0, -1).empty());
    EXPECT_FALSE(hls.image_m3u8().empty());
}

TEST(HlsMedia, FlacAudioAndAssSubtitleAreTranscodedToAacAndWebVtt) {
    const std::string path = std::string(HLS_TEST_FIXTURE_DIR) + "/flac-ass.mkv";
    if (!std::filesystem::exists(path)) {
        GTEST_SKIP() << "missing fixture " << path << "; run `npm run test:fixtures` first";
    }

    initFFmpegLogging();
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

    const auto toString = [](const std::vector<uint8_t>& bytes) {
        return std::string(bytes.begin(), bytes.end());
    };

    ASSERT_GE(hls.size(), 2);
    const std::string master = toString(hls.master());
    // 夹具流顺序固定为 video=0、audio=1、subtitle=2；master 必须声明字幕轨道。
    EXPECT_NE(master.find("#EXT-X-MEDIA:TYPE=SUBTITLES"), std::string::npos);
    EXPECT_NE(master.find("URI=\"2/subtitle.m3u8\""), std::string::npos);
    EXPECT_NE(master.find("DEFAULT=YES"), std::string::npos);

    const std::string subtitle_playlist = toString(hls.subtitle_m3u8(2));
    EXPECT_NE(subtitle_playlist.find("#EXTM3U"), std::string::npos);
    EXPECT_NE(subtitle_playlist.find("#EXT-X-ENDLIST"), std::string::npos);
    EXPECT_NE(subtitle_playlist.find("0.vtt\n"), std::string::npos);
    EXPECT_NE(subtitle_playlist.find("1.vtt\n"), std::string::npos);

    const std::string first_vtt = toString(hls.subtitle(2, 0));
    EXPECT_EQ(first_vtt.rfind("WEBVTT\n\n", 0), 0u);
    // ASS 覆盖标签 {\an8} 与 \N 必须被 parseAss 转成纯文本和换行。
    EXPECT_NE(first_vtt.find("Hello ASS\nSecond line"), std::string::npos);
    EXPECT_EQ(first_vtt.find('{'), std::string::npos);
    EXPECT_EQ(first_vtt.find("\\N"), std::string::npos);
    // 跨分片字幕在首段截断到首段终点。
    EXPECT_NE(first_vtt.find("Crosses boundary"), std::string::npos);
    const std::string second_vtt = toString(hls.subtitle(2, 1));
    EXPECT_EQ(second_vtt.rfind("WEBVTT\n\n", 0), 0u);
    EXPECT_NE(second_vtt.find("00:00:04.004 --> 00:00:04.500"), std::string::npos);
    EXPECT_NE(second_vtt.find("Hello ASS\nSecond line"), std::string::npos);

    int64_t previous_last_dts = AV_NOPTS_VALUE;
    for (int index = 0; index < hls.size(); ++index) {
        const size_t log_mark = sink.mark();
        const std::vector<uint8_t> segment = hls.ts(index);
        const std::vector<std::string> segment_logs = sink.since(log_mark);
        ASSERT_FALSE(segment.empty());

        bool saw_flac_to_aac = false;
        for (const std::string& line : segment_logs) {
            EXPECT_EQ(line.find("Audio transcoding failed"), std::string::npos)
                << "segment " << index << " log: " << line;
            EXPECT_EQ(line.find("Write audio packet failed"), std::string::npos)
                << "segment " << index << " log: " << line;
            EXPECT_EQ(line.find("non monotonically increasing"), std::string::npos)
                << "segment " << index << " log: " << line;
            if (line.find("sourceCodec=flac") != std::string::npos &&
                line.find("outputCodec=aac") != std::string::npos) {
                saw_flac_to_aac = true;
            }
        }
        EXPECT_TRUE(saw_flac_to_aac) << "segment " << index << " did not log FLAC->AAC transcoding";

        TsAnalysis analysis;
        std::string error;
        ASSERT_TRUE(analyzeTs(segment, analysis, error)) << error;
        ASSERT_GT(analysis.video_packets, 0);
        EXPECT_TRUE(analysis.dts_strictly_increasing) << "segment " << index;
        EXPECT_GT(analysis.decoded_frames, 0) << "segment " << index;

        ASSERT_TRUE(analysis.has_audio) << "segment " << index << " has no audio stream";
        EXPECT_EQ(analysis.audio_codec, AV_CODEC_ID_AAC) << "segment " << index;
        EXPECT_EQ(analysis.audio_sample_rate, 48000) << "segment " << index;
        EXPECT_EQ(analysis.audio_channels, 1) << "segment " << index;
        EXPECT_GT(analysis.audio_packets, 0) << "segment " << index;
        EXPECT_GT(analysis.decoded_audio_frames, 0) << "segment " << index;
        ASSERT_NE(analysis.first_audio_pts, AV_NOPTS_VALUE) << "segment " << index;
        // 等待首部视频 dts 时暂存的音频不能被丢弃或大幅错位：音轨起点应与视频起点对齐。
        const int64_t audio_video_start_delta = analysis.first_audio_pts - analysis.first_video_dts;
        EXPECT_LE(audio_video_start_delta < 0 ? -audio_video_start_delta : audio_video_start_delta, 9000)
            << "segment " << index << " audio starts misaligned with video";

        if (previous_last_dts != AV_NOPTS_VALUE) {
            ASSERT_NE(analysis.first_video_dts, AV_NOPTS_VALUE);
            EXPECT_GT(analysis.first_video_dts, previous_last_dts) << "segment " << index;
        }
        previous_last_dts = analysis.last_video_dts;
    }

    EXPECT_TRUE(hls.subtitle(2, hls.size()).empty());
}
