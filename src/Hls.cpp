// Hls.cpp

#include <Hls.h>
#include <iostream>
#include <cmath>
#include <algorithm>

Hls::Hls(const std::string& input_path, int segment_duration) : input_path(input_path) {
    AVFormatContext* input_ctx = nullptr;

    if (avformat_open_input(&input_ctx, input_path.c_str(), nullptr, nullptr) < 0) {
        throw std::runtime_error("Failed to open input file");
    }

    if (avformat_find_stream_info(input_ctx, nullptr) < 0) {
        avformat_close_input(&input_ctx);
        throw std::runtime_error("Failed to find stream info");
    }

    // 找到 video stream
    video_stream_index = av_find_best_stream(input_ctx, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);

    if (video_stream_index < 0) {
        avformat_close_input(&input_ctx);
        throw std::runtime_error("Failed to find video stream");
    }

    AVStream* video_stream = input_ctx->streams[video_stream_index];

    // 很多视频 input_ctx->duration == AV_NOPTS_VALUE
    if (video_stream->duration != AV_NOPTS_VALUE) {
        duration = video_stream->duration * av_q2d(video_stream->time_base);
    } else {
        duration = input_ctx->duration / (double) AV_TIME_BASE;
    }

    video_time_base = video_stream->time_base;

    AVPacket pkt{};

    double last_segment_time = 0;

    while (av_read_frame(input_ctx, &pkt) >= 0) {
        if (pkt.stream_index != video_stream_index) {
            av_packet_unref(&pkt);
            continue;
        }

        int64_t pts = pkt.pts;
        if (pts == AV_NOPTS_VALUE) {
            pts = pkt.dts;
        }
        if (pts == AV_NOPTS_VALUE) {
            av_packet_unref(&pkt);
            continue;
        }

        double time_sec = pts * av_q2d(video_time_base);

        // 只在关键帧切片
        if (!(pkt.flags & AV_PKT_FLAG_KEY)) {
            av_packet_unref(&pkt);
            continue;
        }

        // 第一段直接创建
        if (segments.empty()) {
            HlsSegment seg;
            seg.index = 0;
            seg.start_pts = pts;
            seg.start_time = time_sec;

            segments.push_back(seg);
            last_segment_time = time_sec;

            av_packet_unref(&pkt);
            continue;
        }

        if (time_sec - last_segment_time >= segment_duration) {
            HlsSegment seg;
            seg.index = segments.size();
            seg.start_pts = pts;
            seg.start_time = time_sec;

            segments.push_back(seg);

            last_segment_time = time_sec;
        }

        av_packet_unref(&pkt);
    }

    double tb = av_q2d(video_time_base);

    for (size_t i = 0; i < segments.size(); i++) {
        if (i + 1 < segments.size()) {
            // 直接使用下一个分片的 start_pts 作为 end_pts
            segments[i].end_pts = segments[i + 1].start_pts;

            segments[i].duration = std::max(0.1, (segments[i].end_pts - segments[i].start_pts) * tb);
        } else {
            segments[i].duration = std::max(0.1, duration - segments[i].start_time);

            segments[i].end_pts = segments[i].start_pts + static_cast<int64_t>(segments[i].duration / tb);
        }
    }

    avformat_close_input(&input_ctx);

    try {
        for (int i = 0; i < pool_size; i++) {
            AVFormatContext* ctx = nullptr;

            if (avformat_open_input(&ctx, input_path.c_str(), nullptr, nullptr) < 0) {
                throw std::runtime_error("Failed to open input file");
            }

            if (avformat_find_stream_info(ctx, nullptr) < 0) {
                avformat_close_input(&ctx);
                throw std::runtime_error("Failed to find stream info");
            }

            ctx_pool.push_back(ctx);
        }
    } catch (const std::exception& e) {
        for (auto& ctx : ctx_pool) {
            avformat_close_input(&ctx);
        }
    }

}

Hls::~Hls() {
    for (auto& ctx : ctx_pool) {
        avformat_close_input(&ctx);
    }
};

std::vector<uint8_t> Hls::m3u8() {
    if (!m3u8_cache.empty()) {
        return m3u8_cache;
    }

    // 构建 m3u8 内容
    std::string playlist;

    playlist += "#EXTM3U\n";
    playlist += "#EXT-X-VERSION:3\n";

    int max_duration = 0;
    for (auto& seg : segments) {
        max_duration = std::max(max_duration, (int) ceil(seg.duration));
    }

    playlist += "#EXT-X-TARGETDURATION:" + std::to_string(max_duration) + "\n";
    playlist += "#EXT-X-MEDIA-SEQUENCE:0\n";
    playlist += "#EXT-X-PLAYLIST-TYPE:VOD\n"; // 点播类型，支持拖拽

    for (auto& seg : segments) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%.3f", seg.duration);
        playlist += "#EXTINF:";
        playlist += buf;
        playlist += ",\n";
        playlist += std::to_string(seg.index) + ".ts\n";
    }

    playlist += "#EXT-X-ENDLIST\n";

    m3u8_cache = std::vector<uint8_t>(playlist.begin(), playlist.end());

    return m3u8_cache;
}

std::vector<uint8_t> Hls::ts(int index) {
    return generateSegment(index);
}

std::vector<uint8_t> Hls::generateSegment(int index) {
    std::vector<uint8_t> segment_data;

    if (index < 0 || index >= segments.size()) {
        return segment_data;
    }

    // 使用 RAII 包装器管理所有 FFmpeg 资源
    struct FFmpegResourceGuard {
        AVFormatContext* input_ctx;
        AVFormatContext*& output_ctx;
        AVIOContext*& pb;
        AVBSFContext*& bsf;
        uint8_t*& buffer;
        std::function<void(AVFormatContext*)> releaseCtx;

        FFmpegResourceGuard(
            AVFormatContext* input_ctx,
            AVFormatContext*& output_ctx,
            AVIOContext*& pb,
            AVBSFContext*& bsf,
            uint8_t*& buffer,
            std::function<void(AVFormatContext*)> releaseCtx
        )
            : input_ctx(input_ctx),
            output_ctx(output_ctx),
            pb(pb),
            bsf(bsf),
            buffer(buffer),
            releaseCtx(releaseCtx) {}

        ~FFmpegResourceGuard() {
            if (buffer) {
                av_free(buffer);
            }
            if (bsf) {
                av_bsf_free(&bsf);
            }
            if (output_ctx) {
                if (pb) {
                    avio_close_dyn_buf(pb, &buffer);
                }
                avformat_free_context(output_ctx);
            }
            if (input_ctx) {
                releaseCtx(input_ctx);
                input_ctx = nullptr;
            }
        }

        FFmpegResourceGuard(const FFmpegResourceGuard&) = delete;
        FFmpegResourceGuard& operator=(const FFmpegResourceGuard&) = delete;
    };

    // 管理资源
    AVFormatContext* input_ctx = acquireCtx();
    AVFormatContext* output_ctx = nullptr;
    AVIOContext* pb = nullptr;
    AVBSFContext* bsf = nullptr;
    // 获取内存 buffer
    uint8_t* buffer = nullptr;

    FFmpegResourceGuard guard(
        input_ctx,
        output_ctx,
        pb,
        bsf,
        buffer,
        [this](AVFormatContext* ctx) {
        this->releaseCtx(ctx);
    });

    auto handleError = [&](const char* msg, int ret = 0) -> std::vector<uint8_t> {
        if (ret < 0) {
            char err_buf[AV_ERROR_MAX_STRING_SIZE];
            av_strerror(ret, err_buf, sizeof(err_buf));
            std::cerr << msg << ": " << err_buf << std::endl;
        } else {
            std::cerr << msg << std::endl;
        }
        return {};// 返回空 vector，RAII 会自动清理资源
    };

    HlsSegment& seg = segments[index];

    int64_t start_pts = seg.start_pts;
    int64_t end_pts = seg.end_pts;

    // seek 到目标时间
    if (int ret = avformat_seek_file(
        input_ctx,
        video_stream_index,
        INT64_MIN,
        start_pts,
        INT64_MAX,
        AVSEEK_FLAG_BACKWARD); ret < 0) {
        return handleError("Seek failed", ret);
    }
    avformat_flush(input_ctx);

    // 创建输出 ts 容器
    if (int ret = avformat_alloc_output_context2(&output_ctx, nullptr, "mpegts", nullptr); ret < 0) {
        return handleError("Failed to alloc output context", ret);
    }

    int stream_index = 0;
    std::vector<int> stream_map(input_ctx->nb_streams, -1);

    // 创建输出流
    for (unsigned int i = 0; i < input_ctx->nb_streams; i++) {
        AVStream* in_stream = input_ctx->streams[i];
        AVCodecParameters* codecpar = in_stream->codecpar;

        if (codecpar->codec_type != AVMEDIA_TYPE_VIDEO &&
            codecpar->codec_type != AVMEDIA_TYPE_AUDIO) {
            continue;
        }

        if (in_stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            AVCodecID acodec = codecpar->codec_id;
            // 过滤 ts 不支持的音频 codec
            if (acodec != AV_CODEC_ID_AAC &&
                acodec != AV_CODEC_ID_MP3 &&
                acodec != AV_CODEC_ID_AC3) {
                continue;
            }
        }

        AVStream* out_stream = avformat_new_stream(output_ctx, nullptr);
        if (!out_stream) {
            return handleError("Failed to create output stream");
        }

        if (int ret = avcodec_parameters_copy(out_stream->codecpar, codecpar); ret < 0) {
            return handleError("Failed to copy codec parameters", ret);
        }

        // 创建输出流时，设置时间基与输入流相同
        out_stream->time_base = in_stream->time_base;
        stream_map[i] = stream_index++;
    }

    // 内存 IO
    if (int ret = avio_open_dyn_buf(&pb); ret < 0) {
        return handleError("Failed to open dynamic buffer", ret);
    }
    output_ctx->pb = pb;

    AVDictionary* opts = nullptr;

    // 关键参数：
    // - mpegts_flags=resend_headers：确保每个切片都包含完整的 header
    av_dict_set(&opts, "mpegts_flags", "resend_headers+initial_discontinuity", 0);
    av_dict_set(&opts, "muxdelay", "0", 0);
    av_dict_set(&opts, "muxpreload", "0", 0);
    av_dict_set(&opts, "mpegts_copyts", "1", 0);

    // 写 header
    if (int ret = avformat_write_header(output_ctx, &opts); ret < 0) {
        av_dict_free(&opts);
        return handleError("Failed to write header", ret);
    }
    av_dict_free(&opts);

    AVCodecParameters* codecpar = input_ctx->streams[video_stream_index]->codecpar;
    try {
        setupBitstreamFilter(codecpar->codec_id, input_ctx->streams[video_stream_index], bsf);
    } catch (const std::exception& e) {
        return handleError(e.what());
    }

    // demux + remux 循环
    // 读取和写入 packets
    AVPacket pkt{};
    bool video_started = false;

    while (av_read_frame(input_ctx, &pkt) >= 0) {
        int in_index = pkt.stream_index;
        double last_dts = AV_NOPTS_VALUE;

        if (in_index < 0 || in_index >= (int) stream_map.size() || stream_map[in_index] < 0) {
            av_packet_unref(&pkt);
            continue;
        }

        if (!video_started && in_index != video_stream_index) {
            av_packet_unref(&pkt);
            continue;
        }

        AVStream* in_stream = input_ctx->streams[in_index];
        AVStream* out_stream = output_ctx->streams[stream_map[in_index]];

        if (pkt.pts == AV_NOPTS_VALUE && pkt.dts == AV_NOPTS_VALUE) {
            av_packet_unref(&pkt);
            continue;
        }

        if (in_index == video_stream_index) {
            // 结束处理不要判断下一帧是不是关键帧
            // 使用 pts 判断，pts 是整数
            if (pkt.pts >= end_pts) {
                av_packet_unref(&pkt);
                break;
            }

            if (!video_started) {
                if (!(pkt.flags & AV_PKT_FLAG_KEY)) {
                    av_packet_unref(&pkt);
                    continue;
                }
                // 视频第一帧必须是 key frame，未开始播放时只要不是关键帧就跳过
                video_started = true;
            }
        }

        av_packet_rescale_ts(&pkt, in_stream->time_base, out_stream->time_base);

        pkt.time_base = out_stream->time_base;

        if (pkt.dts > pkt.pts) {
            pkt.pts =
                pkt.dts = pkt.pts + pkt.dts + last_dts + 1
                - FFMIN3(pkt.pts, pkt.dts, last_dts + 1)
                - FFMAX3(pkt.pts, pkt.dts, last_dts + 1);
        }

        AVCodecParameters* codecpar = in_stream->codecpar;
        if ((codecpar->codec_type == AVMEDIA_TYPE_AUDIO || codecpar->codec_type == AVMEDIA_TYPE_VIDEO || codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) &&
            pkt.dts != AV_NOPTS_VALUE &&
            last_dts != AV_NOPTS_VALUE
        ) {
            int64_t max = last_dts + !(output_ctx->oformat->flags & AVFMT_TS_NONSTRICT);
            if (pkt.dts < max) {
                if (pkt.pts >= pkt.dts) {
                    pkt.pts = FFMAX(pkt.pts, max);
                }
                pkt.dts = max;
            }
        }

        last_dts = pkt.dts;

        pkt.stream_index = stream_map[in_index];

        pkt.pos = -1;

        if (bsf && in_index == video_stream_index) {
            // pkt becomes owned by bsf
            // send_packet 后不应该再 unref 原 packet
            if (av_bsf_send_packet(bsf, &pkt) < 0) {
                continue;
            }

            while (av_bsf_receive_packet(bsf, &pkt) == 0) {
                if (av_interleaved_write_frame(output_ctx, &pkt) < 0) {
                    av_packet_unref(&pkt);
                    break;
                }
                av_packet_unref(&pkt);
            }
        } else {
            if (av_interleaved_write_frame(output_ctx, &pkt) < 0) {
                av_packet_unref(&pkt);
                break;
            }
            av_packet_unref(&pkt);
        }
    }
    // 结束 mux

    // 写 trailer
    av_write_trailer(output_ctx);

    if (pb) {
        int size = avio_close_dyn_buf(pb, &buffer);
        pb = nullptr;
        if (size > 0 && buffer) {
            segment_data.assign(buffer, buffer + size);
        }
    }

    return segment_data;
}

void Hls::setupBitstreamFilter(AVCodecID codec_id, AVStream* stream, AVBSFContext*& bsf) {
    // 初始化 h264 bitstream filter
    const AVBitStreamFilter* filter = nullptr;

    switch (codec_id) {
        case AV_CODEC_ID_H264:
            filter = av_bsf_get_by_name("h264_mp4toannexb");
            break;
        case AV_CODEC_ID_HEVC:
            filter = av_bsf_get_by_name("hevc_mp4toannexb");
            break;
        case AV_CODEC_ID_MPEG2VIDEO:
            // MPEG2 在 TS 中通常不需要转换
            filter = nullptr;
            break;
        default:
            throw std::runtime_error("Unsupported codec: " +
                                 std::string(avcodec_get_name(codec_id)));
    }

    if (filter) {
        if (av_bsf_alloc(filter, &bsf) < 0) {
            throw std::runtime_error("Failed to allocate bitstream filter");
        }

        if (avcodec_parameters_copy(bsf->par_in, stream->codecpar) < 0) {
            av_bsf_free(&bsf);
            throw std::runtime_error("Failed to copy codec parameters");
        }

        bsf->time_base_in = stream->time_base;

        if (av_bsf_init(bsf) < 0) {
            av_bsf_free(&bsf);
            throw std::runtime_error("Failed to initialize bitstream filter");
        }
    }
}

AVFormatContext* Hls::acquireCtx() {
    std::unique_lock<std::mutex> lock(ctx_pool_mutex);
    pool_cv.wait(lock, [this] { return !ctx_pool.empty(); });

    AVFormatContext* ctx = ctx_pool.back();
    ctx_pool.pop_back();

    avformat_flush(ctx);

    return ctx;
}

void Hls::releaseCtx(AVFormatContext* ctx) {
    avformat_flush(ctx);
    {
        std::lock_guard<std::mutex> lock(ctx_pool_mutex);
        ctx_pool.push_back(ctx);
    }
    pool_cv.notify_one();
}
