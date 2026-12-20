// Hls.cpp

#include <Hls.h>
#include <HlsAudioTranscoder.h>
#include <HlsImageTrack.h>
#include <FFmpegLog.h>
#include <hls_packet_timing.h>

namespace {

    // hls_packet_timing 刻意不依赖 FFmpeg，用独立的哨兵值表示"没有时间戳"。
    // 这里在编译期确认它与 FFmpeg 的 AV_NOPTS_VALUE 完全一致，避免两边悄悄跑偏。
    static_assert(kHlsNoPts == AV_NOPTS_VALUE, "kHlsNoPts must match AV_NOPTS_VALUE");

    // FFmpeg 的很多 API 返回负数错误码；av_strerror 可以把它转成人能看懂的错误文本。
    std::string ffError(int ret) {
        char err[AV_ERROR_MAX_STRING_SIZE] = { 0 };
        av_strerror(ret, err, sizeof(err));
        return std::string(err);
    }

    // MPEG-TS 容器并不是任意音频编码都能直接封装。
    // 这里列出直接 remux 的白名单；不在列表里的音频流统一在当前 TsWorker 内转为 AAC。
    bool isTsAudioCodec(AVCodecID codec_id) {
        switch (codec_id) {
            case AV_CODEC_ID_AAC:
            case AV_CODEC_ID_MP2:
            case AV_CODEC_ID_MP3:
            case AV_CODEC_ID_AC3:
            case AV_CODEC_ID_EAC3:
            case AV_CODEC_ID_DTS:
            case AV_CODEC_ID_TRUEHD:
                return true;
            default:
                // 其他音频编码不能直接写入 TS，交给实时 AAC 转码链。
                return false;
        }
    }

    // 本项目的 TS 分片承载主视频流和全部音频流。白名单音频直接 remux，其他音频
    // 在当前 TsWorker 内转为 AAC；字幕仍单独转成 WebVTT，不混进 MPEG-TS。
    bool shouldMuxToTs(const AVCodecParameters* codecpar, bool is_primary_video) {
        if (!codecpar) {
            return false;
        }

        if (codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            return is_primary_video;
        }

        if (codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            return true;
        }

        return false;
    }

    // avcodec_parameters_copy 只复制编码参数；time_base、帧率、SAR、metadata 属于 AVStream 层面的信息。
    // remux 时补齐这些字段，可以减少播放器遇到时间戳、画面比例或轨道信息异常的概率。
    void copyStreamProperties(AVStream* out_stream, AVStream* in_stream) {
        out_stream->time_base = in_stream->time_base;
        out_stream->avg_frame_rate = in_stream->avg_frame_rate;
        out_stream->r_frame_rate = in_stream->r_frame_rate;
        out_stream->sample_aspect_ratio = in_stream->sample_aspect_ratio;
        out_stream->start_time = AV_NOPTS_VALUE;
        av_dict_copy(&out_stream->metadata, in_stream->metadata, 0);
    }

    // pts 是流自己的时间单位，必须乘以 time_base 才能得到秒。
    // 字幕时间也遵守这个规则；后续再叠加字幕事件内部的 display_time。
    double subtitleTimeBase(AVStream* st, int64_t pts) {
        if (!st || pts == AV_NOPTS_VALUE) {
            return 0;
        }
        return pts * av_q2d(st->time_base);
    }

    std::string formatDuration(double duration) {
        // HLS 的 EXTINF 时长通常保留小数；这里统一保留 3 位，生成类似 2.000 的文本。
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(3) << duration;
        return oss.str();
    }

    std::string codecName(AVCodecID codec_id) {
        // 把 FFmpeg 的 codec id 转成可读名称，便于 Node 端日志展示，例如 h264、aac、ass。
        const char* name = avcodec_get_name(codec_id);
        return name ? std::string(name) : "unknown";
    }

    std::string mediaTypeName(AVMediaType type) {
        // 把 AVMEDIA_TYPE_* 转成 video/audio/subtitle 等字符串，日志里比数字直观。
        const char* name = av_get_media_type_string(type);
        return name ? std::string(name) : "unknown";
    }

    struct PacketDeleter {
        void operator()(AVPacket* packet) const {
            av_packet_free(&packet);
        }
    };

    using PacketPtr = std::unique_ptr<AVPacket, PacketDeleter>;

    // 把 bitstream filter 内部已经可取的 packet 全部取出并写入 muxer。
    //
    // bsf 采用"送入 packet -> 取出 packet"的模型，一个输入可能产生零个或多个输出；
    // 这里的返回值必须被调用方检查：写失败的 packet 会从输出里消失，若它是后续帧的
    // 参考帧，分片生成仍会“成功”返回，直到播放时才暴露为该段画面无法解码。
    //
    // @param pkt 复用的 packet 容器；send 成功时所有权已转移给 bsf，这里只接收输出。
    // @param out_index 主视频在输出容器中的流序号。
    // @param err_msg 失败时写入可读原因，由 generateSegment 的 cleanup 统一记录。
    // @return 0 表示当前没有更多输出（EAGAIN/EOF 都算正常结束），<0 为 FFmpeg 错误码。
    int drainBitstreamFilter(
        AVBSFContext* bsf,
        AVFormatContext* output_ctx,
        AVPacket& pkt,
        int out_index,
        std::string& err_msg
    ) {
        while (true) {
            const int receive_ret = av_bsf_receive_packet(bsf, &pkt);
            if (receive_ret == AVERROR(EAGAIN) || receive_ret == AVERROR_EOF) {
                return 0;
            }
            if (receive_ret < 0) {
                err_msg = "Receive packet from bitstream filter failed: " + ffError(receive_ret);
                return receive_ret;
            }

            // 输出流的 time_base 与输入一致，这里只改流序号和 pos，不再调整时间戳。
            pkt.stream_index = out_index;
            pkt.pos = -1;
            const int write_ret = av_interleaved_write_frame(output_ctx, &pkt);
            av_packet_unref(&pkt);
            if (write_ret < 0) {
                err_msg = "Write video packet failed: " + ffError(write_ret);
                return write_ret;
            }
        }
    }

}

// 接收 N-API 已校验的配置，同步探测媒体、解析字幕并以视频 time_base 下的整数 KEY PTS 确定分片。
// 时间轴确定后才把分片/配置快照交给图片轨道；这里只准备元数据，不创建图片解码线程。
// 图片轨道创建阶段若失败，须清理已入池的原始 FFmpeg context，再把异常交还构造调用方。
Hls::Hls(
    const std::string& input_path,
    int segment_duration,
    std::string media_m3u8_name,
    std::string subtitle_m3u8_name,
    LogCallback log_callback,
    int context_pool_size,
    std::string image_m3u8_name,
    HlsImageConfig image_config
) : input_path(input_path), media_m3u8_name(media_m3u8_name), subtitle_m3u8_name(subtitle_m3u8_name), log_callback(log_callback), pool_size(std::max(1, context_pool_size)) {
    FFmpegLogScope ffmpeg_log_scope(log_callback);
    AVFormatContext* input_ctx = nullptr;

    log("debug", "Opening input: " + input_path);
    log("debug", "Input context pool size=" + std::to_string(pool_size));
    // 打开输入容器。这里的容器可以是 mp4/mkv/flv 等，FFmpeg 会根据文件探测 demuxer。
    if (avformat_open_input(&input_ctx, input_path.c_str(), nullptr, nullptr) < 0) {
        throw std::runtime_error("Failed to open input file");
    }

    log("debug", "Reading stream info");
    // 读取流信息，例如视频/音频/字幕轨、时长、time_base、codecpar 等。
    if (avformat_find_stream_info(input_ctx, nullptr) < 0) {
        avformat_close_input(&input_ctx);
        throw std::runtime_error("Failed to find stream info");
    }

    // 找到 video stream
    // 找到最合适的视频流；后面用它的关键帧作为 HLS 分片边界。
    video_stream_index = av_find_best_stream(input_ctx, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);

    if (video_stream_index < 0) {
        avformat_close_input(&input_ctx);
        throw std::runtime_error("Failed to find video stream");
    }
    log("info", "Selected video stream index=" + std::to_string(video_stream_index));

    AVStream* video_stream = input_ctx->streams[video_stream_index];

    // 很多视频 input_ctx->duration == AV_NOPTS_VALUE
    // 有些容器级时长 input_ctx->duration 不可靠，优先使用视频流自己的 duration。
    if (video_stream->duration != AV_NOPTS_VALUE) {
        duration = video_stream->duration * av_q2d(video_stream->time_base);
    } else {
        duration = input_ctx->duration / (double) AV_TIME_BASE;
    }

    video_time_base = video_stream->time_base;

    // 字幕处理
    // 扫描字幕流：这里只记录轨道信息，实际字幕文本会在下面通过 decoder 解出来。
    std::vector<int> subtitle_streams;
    for (unsigned int i = 0; i < input_ctx->nb_streams; i++) {
        if (input_ctx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) {
            subtitle_streams.push_back(i);
            AVStream* st = input_ctx->streams[i];
            std::string lang = "und";
            std::string name = lang;
            AVDictionaryEntry* tag = av_dict_get(st->metadata, "language", NULL, 0);
            if (tag && tag->value) {
                lang = tag->value;
            }
            AVDictionaryEntry* title = av_dict_get(st->metadata, "title", NULL, 0);
            if (title && title->value) {
                name = title->value;
            } else {
                name = lang;
            }

            SubtitleTrack track;
            track.stream_index = i;
            track.language = lang;
            track.name = name;
            subtitle_tracks[i] = track;
            log(
                "debug",
                "Found subtitle stream index=" + std::to_string(i) +
                    ", codec=" + codecName(st->codecpar->codec_id) +
                    ", language=" + lang +
                    ", name=" + name
            );
        }
    }

    // 为每个字幕流创建 decoder
    // 为每个字幕流创建 decoder。文本字幕、ASS、mov_text 等最终都尝试归一化为 WebVTT 文本。
    std::unordered_map<int, AVCodecContext*> subtitle_decoders;
    for (int idx : subtitle_streams) {
        AVStream* st = input_ctx->streams[idx];
        const AVCodec* dec = avcodec_find_decoder(st->codecpar->codec_id);
        if (!dec) {
            log(
                "warn",
                "Skipping subtitle stream index=" + std::to_string(idx) +
                    ": decoder not found for codec=" + codecName(st->codecpar->codec_id)
            );
            continue;
        }
        AVCodecContext* ctx = avcodec_alloc_context3(dec);
        if (!ctx) {
            log("warn", "Skipping subtitle stream index=" + std::to_string(idx) + ": decoder context allocation failed");
            continue;
        }
        if (avcodec_parameters_to_context(ctx, st->codecpar) < 0) {
            log("warn", "Skipping subtitle stream index=" + std::to_string(idx) + ": failed to copy decoder parameters");
            avcodec_free_context(&ctx);
            continue;
        }
        if (avcodec_open2(ctx, dec, NULL) < 0) {
            log("warn", "Skipping subtitle stream index=" + std::to_string(idx) + ": failed to open decoder");
            avcodec_free_context(&ctx);
            continue;
        }
        log("debug", "Opened subtitle decoder for stream index=" + std::to_string(idx));
        subtitle_decoders[idx] = ctx;
    }

    AVPacket pkt{};

    // deque 删元素复杂度低
    std::unordered_map<int, std::deque<SubtitleItem>> subtitle_items;
    std::unordered_map<std::string, int> repeat_check;
    int64_t last_segment_pts = AV_NOPTS_VALUE;
    int64_t last_video_pts = AV_NOPTS_VALUE;

    // demux + remux 循环：从输入容器读 packet，再写入输出容器。
    // 这里不解码帧，也不重新编码；只是换容器和必要的码流格式。
    while (av_read_frame(input_ctx, &pkt) >= 0) {
        if (subtitle_decoders.count(pkt.stream_index)) {
            // 提取字幕信息
            // 字幕 packet 不能直接给浏览器播放，需要先解码成 AVSubtitle，再转成 WebVTT 文本。
            AVCodecContext* dec_ctx = subtitle_decoders[pkt.stream_index];
            AVSubtitle sub;
            int got = 0;
            if (avcodec_decode_subtitle2(dec_ctx, &sub, &got, &pkt) < 0 || !got) {
                av_packet_unref(&pkt);
                continue;
            }

            AVStream* st = input_ctx->streams[pkt.stream_index];
            double tb = av_q2d(st->time_base);
            int64_t pts = pkt.pts;
            if (pts == AV_NOPTS_VALUE) {
                pts = pkt.dts;
            }
            if (pts == AV_NOPTS_VALUE) {
                pts = 0;
            }

            // packet_start 是字幕包在全片时间轴上的起点，单位从 pts/time_base 换算成秒。
            double packet_start = subtitleTimeBase(st, pts);
            // start_display_time/end_display_time 是字幕事件相对 packet_start 的毫秒偏移。
            // 优先使用它们，比只看 pkt.duration 更适合 ASS、SRT、mov_text 等字幕格式。
            double start = packet_start + sub.start_display_time / 1000.0;
            double end = start;

            if (sub.end_display_time > sub.start_display_time) {
                end = packet_start + sub.end_display_time / 1000.0;
            } else if (pkt.duration > 0) {
                end = packet_start + pkt.duration * tb;
            }

            for (unsigned int i = 0; i < sub.num_rects; i++) {
                AVSubtitleRect* rect = sub.rects[i];
                if (!rect) {
                    continue;
                }

                std::string txt = normalizeSubtitleText(rect);
                if (txt.empty()) {
                    continue;
                }

                int64_t start_ms = (int64_t) (start * 1000);
                int64_t end_ms = (int64_t) (end * 1000);
                std::string key = std::to_string(pkt.stream_index) + "_" + std::to_string(start_ms) + "_" + std::to_string(end_ms);
                // 同一时间段可能有多块字幕矩形，例如双语字幕或分层 ASS；合并成一个 cue。
                // 合并相同时间的字幕
                if (repeat_check.count(key)) {
                    SubtitleItem& item = subtitle_items[pkt.stream_index][repeat_check[key]];
                    item.text += "\n" + txt;
                } else {
                    SubtitleItem item;
                    item.start_time = start;
                    item.end_time = end;
                    item.text = txt;
                    subtitle_items[pkt.stream_index].push_back(item);
                    repeat_check[key] = subtitle_items[pkt.stream_index].size() - 1;
                }
            }

            // AVSubtitle 内部可能持有动态分配的 rect/text，需要显式释放；packet 也要 unref。
            avsubtitle_free(&sub);
            av_packet_unref(&pkt);
            continue;
        }

        // 后续处理视频
        if (pkt.stream_index != video_stream_index) {
            av_packet_unref(&pkt);
            continue;
        }

        if (pkt.pts == AV_NOPTS_VALUE) {
            av_packet_unref(&pkt);
            continue;
        }

        last_video_pts = pkt.pts;

        // 记录全片最大的 pts-dts 差值，也就是这条流实际出现的最大解码重排跨度。
        // 单位是视频 time_base 的 tick，不是“B 帧个数”，也不能直接当秒数用。
        // generateSegment 在分片起点拿不到 dts 时，用它给首帧定位一个足够保守的 dts；
        // 这里只是统计源文件特征，不参与分片边界计算，也不修改任何时间戳。
        if (pkt.dts != AV_NOPTS_VALUE && pkt.pts > pkt.dts) {
            const int64_t reorder_span = pkt.pts - pkt.dts;
            if (reorder_span > video_reorder_span) {
                video_reorder_span = reorder_span;
            }
        }

        // HLS 分片最好从关键帧开始，否则播放器解码一个新 ts 时可能缺少参考帧而花屏或黑屏。
        if (!(pkt.flags & AV_PKT_FLAG_KEY)) {
            av_packet_unref(&pkt);
            continue;
        }

        if (segments.empty()) {
            HlsSegment seg;
            seg.index = 0;
            seg.start_pts = pkt.pts;

            segments.push_back(seg);
            last_segment_pts = pkt.pts;

            av_packet_unref(&pkt);
            continue;
        }

        const double elapsed =
            (pkt.pts - last_segment_pts) *
            av_q2d(video_time_base);

        if (elapsed >= segment_duration) {
            HlsSegment seg;
            seg.index = static_cast<int>(segments.size());
            seg.start_pts = pkt.pts;

            segments.push_back(seg);
            last_segment_pts = pkt.pts;
        }

        av_packet_unref(&pkt);
    }

    const double tb = av_q2d(video_time_base);

    for (size_t i = 0; i < segments.size(); ++i) {
        if (i + 1 < segments.size()) {
            segments[i].end_pts = segments[i + 1].start_pts;
        } else if (last_video_pts != AV_NOPTS_VALUE) {
            // 最后一个视频数据包归入最后一个分片。
            segments[i].end_pts = last_video_pts + 1;
        } else {
            segments[i].end_pts = segments[i].start_pts + 1;
        }

        segments[i].duration = std::max(
            0.001,
            (segments[i].end_pts - segments[i].start_pts) * tb
        );
    }

    // 字幕整理
    // 字幕分片与视频分片共用同一组 segments，这样播放器请求同一序号时，字幕和视频时间轴能对齐。
    for (auto& [stream_index, items] : subtitle_items) {
        int segment_index = 0;
        if (!subtitle_tracks.count(stream_index)) {
            continue;
        }

        SubtitleTrack& track = subtitle_tracks[stream_index];
        while (segment_index < segments.size()) {
            HlsSegment seg = segments[segment_index];
            const double video_tb = av_q2d(video_time_base);
            double seg_start_time = seg.start_pts * video_tb;
            double seg_end_time = seg.end_pts * video_tb;

            segment_index++;

            // 分片数据写入
            SubtitleSegment subtitle_segment;
            subtitle_segment.start_time = seg_start_time;
            subtitle_segment.duration = seg.duration;
            subtitle_segment.index = seg.index;

            std::ostringstream oss;
            bool has_content = false;
            std::deque<SubtitleItem> next_items;
            // 一条字幕可能跨越多个视频分片，需要把它截断，并把剩余部分放到 next_items 交给下一段继续处理。
            // 此处需要便利每一个字幕元素，因为有的字幕可能贯穿好几个分片
            while (!items.empty()) {
                SubtitleItem item = items.front();
                items.pop_front();

                // 循环中把所有下一次循环需要处理的字幕都放到 next_items 中
                if (item.end_time <= seg_start_time) {
                    continue;
                }
                if (item.start_time >= seg_end_time) {
                    next_items.push_front(item);
                    continue;
                }
                if (item.start_time < seg_start_time) {
                    item.start_time = seg_start_time;
                }
                // 当字幕结束时间大于分片结束时间时，需要切片
                if (item.end_time > seg_end_time) {
                    SubtitleItem next_item = item;
                    next_item.start_time = seg_end_time;
                    next_items.push_front(next_item);

                    item.end_time = seg_end_time;
                    if (item.end_time <= item.start_time) {
                        continue;
                    }

                    goto create_vtt;
                }

                if (item.end_time <= item.start_time) {
                    continue;
                }

            create_vtt:
                oss << createVTT(item);
                has_content = true;
            }

            std::ostringstream final;
            final << "WEBVTT\n\n";

            if (has_content) {
                final << oss.str();
            }

            std::string vtt_str = final.str();
            std::vector<uint8_t> vtt(vtt_str.begin(), vtt_str.end());
            subtitle_segment.data.insert(subtitle_segment.data.end(), vtt.begin(), vtt.end());
            track.segments.push_back(subtitle_segment);

            if (!next_items.empty()) {
                items = std::move(next_items);
            }
        }
    }

    for (auto& [_, ctx] : subtitle_decoders) {
        avcodec_free_context(&ctx);
    }

    // 构造阶段直接打开的 context 也属于池的一部分，必须先计数。
    // 否则后续 acquireCtx 会把它当作“池外 context”，使实际并发数比 pool_size 多 1。
    current_pool_size = 1;
    releaseCtx(input_ctx);

    // 图片轨道必须复用已经确定的视频流、time_base 和分片快照；经 N-API 校验的 image_config
    // 在这里与时间轴信息汇合，后续 master/init/segment/cache 都从同一份配置快照读取。
    try {
        image_track = std::make_unique<HlsImageTrack>(
            input_path,
            std::move(image_m3u8_name),
            video_stream_index,
            video_time_base,
            segments,
            image_config,
            &Hls::imageLog,
            this
        );
        log(
            "info",
            "HLS prepared: segments=" + std::to_string(segments.size()) +
                ", subtitleTracks=" + std::to_string(subtitle_tracks.size())
        );
    } catch (...) {
        // 图片轨道创建或后续准备完成日志抛异常时，Hls 构造未完成，不会执行 Hls 自身析构函数。
        // context 已由 releaseCtx 接管到池中，故在锁内标记关闭并转移指针所有权，锁外逐个释放。
        std::vector<AVFormatContext*> failed_pool;
        {
            std::lock_guard<std::mutex> lock(ctx_pool_mutex);
            shutting_down = true;
            failed_pool.swap(ctx_pool);
            current_pool_size = 0;
        }
        for (AVFormatContext* ctx : failed_pool) {
            avformat_close_input(&ctx);
        }
        throw;
    }
}

Hls::~Hls() {
    FFmpegLogScope ffmpeg_log_scope(log_callback);
    std::vector<AVFormatContext*> ctx_pool_copy;
    {
        std::unique_lock<std::mutex> lock(ctx_pool_mutex);
        shutting_down = true;

        // 已开始生成的切片会在退出前归还 context。析构等待它们结束，避免关闭仍被 FFmpeg 使用的输入上下文。
        pool_cv.notify_all();
        active_ts_cv.wait(lock, [this] { return active_ts_count == 0; });
        ctx_pool_copy.swap(ctx_pool);
    }
    pool_cv.notify_all();
    for (auto& ctx : ctx_pool_copy) {
        avformat_close_input(&ctx);
    }
};

std::vector<uint8_t> Hls::master() {
    auto matchCn = [&](std::string s) {
        // 转小写
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
            return std::tolower(c);
        });
        std::vector<std::string> targets = { "chi", "cn", "zh" };

        return std::any_of(targets.begin(), targets.end(),
            [&](const std::string& t) {
                return s.find(t) != std::string::npos;
        });
        };

    std::ostringstream oss;
    oss << "#EXTM3U\n";
    if (image_track) {
        oss << image_track->masterTag();
    }

    std::string auto_select_lang;
    bool is_first = true;
    bool is_setting = false;

    for (auto& [_, track] : subtitle_tracks) {
        if (matchCn(track.language)) {
            auto_select_lang = track.language;
            break;
        }
    }

    std::vector<int> indices;
    indices.reserve(subtitle_tracks.size());
    for (const auto& [stream_index, _] : subtitle_tracks) {
        indices.push_back(stream_index);
    }
    std::sort(indices.begin(), indices.end());
    // 字幕轨道
    for (int stream_index : indices) {
        const auto& track = subtitle_tracks[stream_index];
        oss << "#EXT-X-MEDIA:TYPE=SUBTITLES,GROUP-ID=\"subs\",NAME=\"" << track.name << "\",LANGUAGE=\"" << track.language << "\","
            << "URI=\"" << stream_index << "/" << subtitle_m3u8_name << ".m3u8\"";
        if ((auto_select_lang.empty() && is_first) || (track.language == auto_select_lang && !is_setting)) {
            oss << ",DEFAULT=YES";
            is_setting = true;
        } else {
            oss << ",DEFAULT=NO";
        }
        is_first = false;
        oss << ",AUTOSELECT=YES\n";
    }

    oss << "#EXT-X-STREAM-INF:BANDWIDTH=1000000,SUBTITLES=\"subs\"\n";
    oss << media_m3u8_name << ".m3u8\n";

    std::string str = oss.str();
    return std::vector<uint8_t>(str.begin(), str.end());
}

std::vector<uint8_t> Hls::media_m3u8() {
    if (!m3u8_cache.empty()) {
        return m3u8_cache;
    }

    // 构建 m3u8 内容
    std::ostringstream oss;

    oss << "#EXTM3U\n";
    oss << "#EXT-X-VERSION:3\n";

    int max_duration = 0;
    for (auto& seg : segments) {
        max_duration = std::max(max_duration, (int) ceil(seg.duration));
    }

    oss << "#EXT-X-TARGETDURATION:" + std::to_string(max_duration) + "\n";
    oss << "#EXT-X-MEDIA-SEQUENCE:0\n";
    oss << "#EXT-X-PLAYLIST-TYPE:VOD\n"; // 点播类型，支持拖拽

    for (auto& seg : segments) {
        oss << "#EXTINF:" << formatDuration(seg.duration) << ",\n";
        oss << std::to_string(seg.index) + ".ts\n";
    }

    oss << "#EXT-X-ENDLIST\n";

    std::string str = oss.str();
    m3u8_cache = std::vector<uint8_t>(str.begin(), str.end());

    return m3u8_cache;
}

Hls::ActiveTsGuard::ActiveTsGuard(Hls& owner) : owner(owner) {
    std::lock_guard<std::mutex> lock(owner.ctx_pool_mutex);
    // 关停判定和计数递增必须在同一临界区，否则可能在判定通过后被 ~Hls() 抢先开始等待。
    active = !owner.shutting_down;
    if (active) {
        ++owner.active_ts_count;
    }
}

Hls::ActiveTsGuard::~ActiveTsGuard() {
    if (!active) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(owner.ctx_pool_mutex);
        --owner.active_ts_count;
    }
    // 唤醒放在锁外：等待方需要重新获得 mutex 才能从 wait 返回，锁内 notify 会让它多阻塞一轮。
    owner.active_ts_cv.notify_all();
}

std::vector<uint8_t> Hls::ts(int index) {
    // 构造即登记活跃分片，析构时归还；关停期间不登记，直接返回空数据。
    // generateSegment 的每条出口（正常返回、提前返回、异常）都由守卫统一收尾。
    ActiveTsGuard guard(*this);
    if (!guard.isActive()) {
        return {};
    }

    return generateSegment(index);
}

std::vector<uint8_t> Hls::subtitle_m3u8(int stream_index) {
    if (subtitle_tracks.find(stream_index) == subtitle_tracks.end()) {
        return {};
    }

    SubtitleTrack& track = subtitle_tracks[stream_index];
    if (track.segments.empty()) {
        return {};
    }

    std::ostringstream oss;

    oss << "#EXTM3U\n";
    oss << "#EXT-X-VERSION:3\n";

    int max_duration = 0;
    for (auto& seg : track.segments) {
        max_duration = std::max(max_duration, (int) ceil(seg.duration));
    }

    oss << "#EXT-X-TARGETDURATION:" + std::to_string(max_duration) + "\n";
    oss << "#EXT-X-MEDIA-SEQUENCE:0\n";
    oss << "#EXT-X-PLAYLIST-TYPE:VOD\n"; // 点播类型，支持拖拽

    for (auto& seg : track.segments) {
        oss << "#EXTINF:" << formatDuration(seg.duration) << ",\n";
        oss << std::to_string(seg.index) + ".vtt\n";
    }

    oss << "#EXT-X-ENDLIST\n";

    std::string str = oss.str();
    return std::vector<uint8_t>(str.begin(), str.end());
}

std::vector<uint8_t> Hls::subtitle(int stream_index, int index) {
    if (subtitle_tracks.find(stream_index) == subtitle_tracks.end()) {
        return {};
    }

    SubtitleTrack& track = subtitle_tracks[stream_index];
    if (index < 0 || index >= track.segments.size()) {
        return {};
    }

    return track.segments[index].data;
}

std::vector<uint8_t> Hls::image_m3u8() {
    return image_track ? image_track->playlist() : std::vector<uint8_t>{};
}

std::vector<uint8_t> Hls::image_init() {
    return image_track ? image_track->initSegment() : std::vector<uint8_t>{};
}

HlsImageTrack::ImageBuffer Hls::image(int index) {
    return image_track ? image_track->segment(index) : HlsImageTrack::ImageBuffer{};
}

// 按既有分片索引从独占借用的输入 context 生成内存 TS。主视频和白名单音频直接
// remux，其他音频在同一个 TsWorker 内实时转为 AAC；start_pts/end_pts 仍只使用视频
// time_base，音频转码不能创建或移动分片边界。
std::vector<uint8_t> Hls::generateSegment(int index) {
    std::vector<uint8_t> segment_data;

    if (index < 0 || index >= segments.size()) {
        return segment_data;
    }

    FFmpegLogScope ffmpeg_log_scope(log_callback);

    int ret = 0;
    std::string err_msg;

    // 管理资源
    // 从输入上下文池借一个 AVFormatContext。
    // AVFormatContext 内部有读指针和缓存状态，不能让多个线程同时 seek/read 同一个实例。
    AVFormatContext* input_ctx = acquireCtx();
    if (!input_ctx) {
        log("error", "Failed to acquire input context");
        return segment_data;
    }

    // output_ctx 是输出容器上下文，这里会被配置成 mpegts muxer。
    AVFormatContext* output_ctx = nullptr;
    AVIOContext* pb = nullptr;
    // bsf 是 bitstream filter 的缩写，中文可以理解为“码流过滤器”。
    // 它不解码/重编码，只改写压缩后的裸码流格式，例如把 MP4 里的 H.264 转成 TS 常用的 Annex B。
    AVBSFContext* bsf = nullptr;
    // 获取内存 buffer
    uint8_t* buffer = nullptr;
    AVDictionary* opts = nullptr;
    // 视频 dts 兜底状态：必须在任何 goto cleanup 之前构造，避免跳转跨过初始化。
    // 具体参数（帧时长、重排量）在写完容器头之后按输出流 time_base 填写。
    HlsDtsTracker video_dts_tracker;
    int repaired_dts_count = 0;
    int skipped_dts_count = 0;

    HlsSegment& seg = segments[index];
    int64_t start_pts = seg.start_pts;
    int64_t end_pts = seg.end_pts;
    log("info", "Generating TS segment " + std::to_string(index));
    log(
        "debug",
        "Segment " + std::to_string(index) +
            " range: startPts=" + std::to_string(start_pts) +
            ", endPts=" + std::to_string(end_pts) +
            ", duration=" + formatDuration(seg.duration)
    );

    int stream_index = 0;
    // stream_map 记录输入流 index 到输出流 index 的映射；值为 -1 表示该输入流不写入 ts。
    std::vector<int> stream_map(input_ctx->nb_streams, -1);
    // 每条非白名单音频流持有自己的 decoder/resampler/AAC encoder，但这些对象都由
    // 当前分片 Worker 顺序驱动，不创建内部线程，也不并发写 output_ctx。
    std::unordered_map<int, std::unique_ptr<HlsAudioTranscoder>> audio_transcoders;

    // demux 的交织顺序可能先返回分片起点后的音频，再返回起点视频关键帧。先有限暂存这些
    // 音频，确认视频起点后按原顺序写入，避免每段开头固定丢失一小段声音。
    std::deque<PacketPtr> pending_audio_packets;
    size_t pending_audio_bytes = 0;
    constexpr size_t max_pending_audio_packets = 4096;
    constexpr size_t max_pending_audio_bytes = 8 * 1024 * 1024;

    // Matroska 等容器 seek 后最先返回的视频包通常缺少 dts，需要读到后续带有效 dts 的包
    // 才能反推解码顺序。这里有限暂存这段首部缺失 dts 的视频包，等锚点出现后统一回填，
    // 避免把首帧 dts 猜得过早导致跨分片解码时间线重叠。上限同时限制包数和字节数。
    constexpr size_t max_pending_leading_video_packets = 32;
    constexpr size_t max_pending_leading_video_bytes = 64 * 1024 * 1024;
    std::deque<PacketPtr> pending_leading_video;
    size_t pending_leading_video_bytes = 0;
    // true 表示当前分片还没能确认视频首部 dts 基准（首包可能还没写或正在暂存）。
    bool leading_dts_phase = true;

    AVPacket pkt{};
    bool video_started = false;

    auto write_audio_packet = [&](AVPacket* audio_packet) -> int {
        const int input_index = audio_packet->stream_index;
        AVStream* input_stream = input_ctx->streams[input_index];
        AVStream* output_stream = output_ctx->streams[stream_map[input_index]];

        auto audio_transcoder = audio_transcoders.find(input_index);
        if (audio_transcoder != audio_transcoders.end()) {
            std::string audio_error;
            int audio_result =
                audio_transcoder->second->push(audio_packet, output_ctx, audio_error);
            if (audio_result < 0) {
                err_msg =
                    "Audio transcoding failed for stream " + std::to_string(input_index) +
                    ", detail=" + audio_error;
            }
            return audio_result;
        }

        // 白名单音频沿用直接 remux 路径，只转换所属流的时间基。
        av_packet_rescale_ts(
            audio_packet,
            input_stream->time_base,
            output_stream->time_base
        );
        audio_packet->stream_index = stream_map[input_index];
        audio_packet->pos = -1;
        int audio_result = av_interleaved_write_frame(output_ctx, audio_packet);
        if (audio_result < 0) {
            err_msg =
                "Write audio packet failed for stream " + std::to_string(input_index);
        }
        return audio_result;
    };

    // 把当前分片已暂存的音频按读取顺序交给 muxer/转码器；返回负值表示写失败，
    // 失败原因已写入 err_msg，由外层 cleanup 统一记录并释放仍留在队列里的包。
    auto flush_pending_audio = [&]() -> int {
        while (!pending_audio_packets.empty()) {
            PacketPtr audio_packet = std::move(pending_audio_packets.front());
            pending_audio_packets.pop_front();
            const int audio_ret = write_audio_packet(audio_packet.get());
            if (audio_ret < 0) {
                return audio_ret;
            }
        }
        pending_audio_bytes = 0;
        return 0;
    };

    // 写入一个已确认属于当前分片的主视频包。
    //
    // 只把输入流 time_base 换算到输出流 time_base，随后由 HlsDtsTracker 补齐/修正异常 dts；
    // explicit_output_dts 非 kHlsNoPts 时表示分片首部缺失 dts 的回填结果，已经是输出流
    // time_base，不再重复换算。BSF 与普通写入两条路径都必须检查错误，写失败的参考帧会让
    // 整段无法解码。
    auto write_video_packet = [&](AVPacket* video_packet, int64_t explicit_output_dts) -> int {
        AVStream* video_in_stream = input_ctx->streams[video_stream_index];
        AVStream* video_out_stream = output_ctx->streams[stream_map[video_stream_index]];
        av_packet_rescale_ts(
            video_packet,
            video_in_stream->time_base,
            video_out_stream->time_base
        );
        video_packet->stream_index = stream_map[video_stream_index];
        video_packet->pos = -1;

        if (explicit_output_dts != kHlsNoPts) {
            video_packet->dts = explicit_output_dts;
        }
        if (video_packet->duration > 0) {
            // 一帧时长（输出 time_base），作为后续缺失 dts 的步进。
            video_dts_tracker.frame_step = video_packet->duration;
        }

        bool dts_repaired = false;
        bool dts_skip = false;
        const int64_t resolved_dts =
            video_dts_tracker.resolve(video_packet->pts, video_packet->dts, &dts_repaired, &dts_skip);
        if (dts_skip) {
            // 该帧的 PTS 已落在已写时间轴之内，又找不到既不回退也不超过 PTS 的 dts。
            // 这类帧无法被正确解码，只能丢弃并计数；正常输入不会走到这里。
            ++skipped_dts_count;
            av_packet_unref(video_packet);
            return 0;
        }
        if (dts_repaired) {
            video_packet->dts = resolved_dts;
            ++repaired_dts_count;
        }

        if (bsf) {
            // bsf 使用“送入 packet -> 取出 packet”的模型。
            // 送进去后，packet 可能被 bsf 接管、改写或延迟输出，所以不要按普通路径重复写入。
            int bsf_ret = av_bsf_send_packet(bsf, video_packet);
            if (bsf_ret == AVERROR(EAGAIN)) {
                // 过滤器里还有没取出的输出。此时不能丢包重试：丢掉的输入可能含参考帧，
                // filter 内部排队的输出也会与输入失配。先把输出排空，再重试一次 send。
                AVPacket drained{};
                const int drain_ret = drainBitstreamFilter(
                    bsf,
                    output_ctx,
                    drained,
                    stream_map[video_stream_index],
                    err_msg
                );
                if (drain_ret < 0) {
                    return drain_ret;
                }
                bsf_ret = av_bsf_send_packet(bsf, video_packet);
            }
            if (bsf_ret < 0) {
                av_packet_unref(video_packet);
                err_msg = "Send video packet to bitstream filter failed: " + ffError(bsf_ret);
                return bsf_ret;
            }

            AVPacket drained{};
            const int drain_ret = drainBitstreamFilter(
                bsf,
                output_ctx,
                drained,
                stream_map[video_stream_index],
                err_msg
            );
            return drain_ret;
        }

        const int write_ret = av_interleaved_write_frame(output_ctx, video_packet);
        av_packet_unref(video_packet);
        if (write_ret < 0) {
            // 写失败必须上报：丢失的 packet 可能是整个 GOP 的参考帧。
            err_msg =
                "Write video packet failed for stream " + std::to_string(video_stream_index) +
                ": " + ffError(write_ret);
            return write_ret;
        }
        return 0;
    };

    // 结束分片首部 dts 等待：先回放暂存音频（与“关键帧确认后再写音频”的顺序一致），
    // 再把暂存的首部视频包写出。
    // anchor_output_dts 为 kHlsNoPts 表示整个等待期间没有拿到有效 dts（或达到缓存
    // 上限/分片结束），此时退回 HlsDtsTracker 自身的缺失 dts 兜底，保证不丢包不误丢段。
    auto flush_leading_video = [&](int64_t anchor_output_dts, int64_t anchor_frame_step) -> int {
        const int audio_ret = flush_pending_audio();
        if (audio_ret < 0) {
            return audio_ret;
        }

        const size_t leading_count = pending_leading_video.size();
        if (leading_count > 0) {
            if (anchor_output_dts != kHlsNoPts) {
                // 已有锚点：按解码顺序向前回填缺失 dts，再依次交给 tracker 做最终合法性检查。
                const std::vector<int64_t> backfilled = hlsBackfillLeadingDts(
                    anchor_output_dts,
                    leading_count,
                    anchor_frame_step
                );
                for (size_t i = 0; i < leading_count; ++i) {
                    PacketPtr video_packet = std::move(pending_leading_video.front());
                    pending_leading_video.pop_front();
                    ++repaired_dts_count;
                    const int video_ret = write_video_packet(video_packet.get(), backfilled[i]);
                    if (video_ret < 0) {
                        return video_ret;
                    }
                }
            } else {
                for (size_t i = 0; i < leading_count; ++i) {
                    PacketPtr video_packet = std::move(pending_leading_video.front());
                    pending_leading_video.pop_front();
                    const int video_ret = write_video_packet(video_packet.get(), kHlsNoPts);
                    if (video_ret < 0) {
                        return video_ret;
                    }
                }
            }
        }
        pending_leading_video_bytes = 0;
        leading_dts_phase = false;
        return 0;
    };

    // seek 到目标时间
    // seek 到当前分片的起始 pts。AVSEEK_FLAG_BACKWARD 表示允许退到前一个关键帧，
    // 这样后面能从关键帧开始写出独立可播放的 ts。
    if ((ret = avformat_seek_file(
        input_ctx,
        video_stream_index,
        INT64_MIN,
        start_pts,
        INT64_MAX,
        AVSEEK_FLAG_BACKWARD)) < 0) {
        err_msg = "Seek failed: " + std::to_string(ret);
        goto cleanup;
    }
    log(
        "debug",
        "Seek completed for TS segment " +
        std::to_string(index) +
        ", targetPts=" +
        std::to_string(start_pts)
    );

    // 创建输出 ts 容器
    // 创建 MPEG-TS 输出容器；这里没有输出文件名，因为后面会接内存 IO。
    if ((ret = avformat_alloc_output_context2(&output_ctx, nullptr, "mpegts", nullptr)) < 0) {
        err_msg = "Alloc output context failed: " + std::to_string(ret);
        goto cleanup;
    }

    // 创建输出流
    for (unsigned int i = 0; i < input_ctx->nb_streams; i++) {
        AVStream* in_stream = input_ctx->streams[i];
        AVCodecParameters* codecpar = in_stream->codecpar;

        // 这里只处理主视频流和音频流；字幕走 WebVTT，不进入 TS。
        if (!shouldMuxToTs(codecpar, i == (unsigned int) video_stream_index)) {
            if (codecpar && codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
                log(
                    "debug",
                    "Skipping non-primary video stream index=" + std::to_string(i) +
                        ", codec=" + codecName(codecpar->codec_id)
                );
            } else if (codecpar) {
                log(
                    "debug",
                    "Skipping non-TS stream index=" + std::to_string(i) +
                        ", type=" + mediaTypeName(codecpar->codec_type) +
                        ", codec=" + codecName(codecpar->codec_id)
                );
            }
            continue;
        }

        AVStream* out_stream = avformat_new_stream(output_ctx, nullptr);
        if (!out_stream) {
            ret = -1;
            err_msg = "Create output stream failed: " + std::to_string(ret);
            goto cleanup;
        }

        stream_map[i] = stream_index++;
        if (codecpar->codec_type == AVMEDIA_TYPE_AUDIO && !isTsAudioCodec(codecpar->codec_id)) {
            std::string audio_error;
            auto transcoder = HlsAudioTranscoder::create(
                in_stream,
                out_stream,
                stream_map[i],
                audio_error
            );
            if (!transcoder) {
                ret = AVERROR(EINVAL);
                err_msg =
                    "Initialize audio transcoder failed for stream " + std::to_string(i) +
                    ", codec=" + codecName(codecpar->codec_id) +
                    ", detail=" + audio_error;
                goto cleanup;
            }
            log(
                "info",
                "Transcoding audio stream input=" + std::to_string(i) +
                    " -> output=" + std::to_string(stream_map[i]) +
                    ", sourceCodec=" + codecName(codecpar->codec_id) +
                    ", outputCodec=aac" +
                    ", sampleRate=" + std::to_string(transcoder->sampleRate()) +
                    ", channels=" + std::to_string(transcoder->channels()) +
                    ", bitRate=" + std::to_string(transcoder->bitRate())
            );
            audio_transcoders.emplace(i, std::move(transcoder));
            continue;
        }

        // 主视频和白名单音频只复制编码参数并更换容器，不做 decode/encode。
        if ((ret = avcodec_parameters_copy(out_stream->codecpar, codecpar)) < 0) {
            err_msg = "Copy codec parameters failed: " + std::to_string(ret);
            goto cleanup;
        }

        // 创建输出流时，设置时间基与输入流相同
        copyStreamProperties(out_stream, in_stream);
        log(
            "debug",
            "Muxing stream input=" + std::to_string(i) +
                " -> output=" + std::to_string(stream_map[i]) +
                ", type=" + mediaTypeName(codecpar->codec_type) +
                ", codec=" + codecName(codecpar->codec_id)
        );
    }

    // 内存 IO
    // 打开 FFmpeg 的动态内存 buffer；muxer 写出的 ts 数据会落到内存里，最后转成 Node Buffer 返回。
    if ((ret = avio_open_dyn_buf(&pb)) < 0) {
        err_msg = "Open dynamic buffer failed: " + std::to_string(ret);
        goto cleanup;
    }
    output_ctx->pb = pb;

    // 关键参数：
    // - mpegts_flags=resend_headers：确保每个切片都包含完整的 header
    // resend_headers 会重复写 PAT/PMT 等节目表信息；所有 segment 属于同一条连续 VOD 时间轴。
    av_dict_set(&opts, "mpegts_flags", "resend_headers", 0);
    // - 独立分片不需要 muxer 做长时间缓存
    // - 每个分片由播放器按需单独请求
    // - 减少首帧延迟
    // muxdelay/muxpreload 设为 0，尽量减少 muxer 为交织音视频而等待的时间。
    av_dict_set(&opts, "muxdelay", "0", 0); // 控制 muxer 缓冲数据的时间，0 表示尽快写 packet
    av_dict_set(&opts, "muxpreload", "0", 0); // 控制 muxer 在开始写之前预加载多少数据，0 表示立刻开始写
    // av_dict_set(&opts, "mpegts_copyts", "1", 0); // 使用输入的时间戳，不做调整

    // 写 header
    // 写容器头；对 mpegts 来说会初始化节目表、流信息等必要结构。
    if ((ret = avformat_write_header(output_ctx, &opts)) < 0) {
        av_dict_free(&opts);
        err_msg = "Write header failed: " + std::to_string(ret);
        goto cleanup;
    }
    av_dict_free(&opts);
    log("debug", "MPEG-TS header written for segment " + std::to_string(index));

    // 视频 dts 兜底状态的参数：写容器头之后输出流 time_base 才固定（mpegts 为 1/90000）。
    {
        AVStream* video_in_stream = input_ctx->streams[video_stream_index];
        AVStream* video_out_stream = output_ctx->streams[stream_map[video_stream_index]];
        int64_t frame_step = 1;
        AVRational frame_rate = av_guess_frame_rate(input_ctx, video_in_stream, nullptr);
        if (frame_rate.num > 0 && frame_rate.den > 0) {
            frame_step = std::max<int64_t>(
                1,
                av_rescale_q(1, av_inv_q(frame_rate), video_out_stream->time_base)
            );
        }
        video_dts_tracker.frame_step = frame_step;
        // 用构造阶段统计到的真实重排跨度给缺失 dts 的首帧定位：再多留一帧余量，
        // 使它落在后续恢复出来的真实 dts 之前；统计不到时才退回 video_delay 估算。
        const int reorder_frames = std::max(0, video_in_stream->codecpar->video_delay);
        const int64_t observed_span = av_rescale_q(
            video_reorder_span,
            video_time_base,
            video_out_stream->time_base
        );
        video_dts_tracker.reorder_margin =
            std::max<int64_t>(observed_span + frame_step, frame_step * (reorder_frames + 1));
    }

    try {
        bool has_bsf = setupBitstreamFilter(
            input_ctx->streams[video_stream_index]->codecpar->codec_id,
            input_ctx->streams[video_stream_index], bsf
        );
        log(
            "debug",
            has_bsf
                ? "Enabled bitstream filter for video codec=" + codecName(input_ctx->streams[video_stream_index]->codecpar->codec_id)
                : "No bitstream filter needed for video codec=" + codecName(input_ctx->streams[video_stream_index]->codecpar->codec_id)
        );
    } catch (const std::exception& e) {
        ret = -1;
        err_msg = "Setup bitstream filter failed: " + std::string(e.what());
        goto cleanup;
    }

    // demux + remux 循环
    // 读取和写入 packets
    while (av_read_frame(input_ctx, &pkt) >= 0) {
        int in_index = pkt.stream_index;

        if (in_index < 0 || in_index >= (int) stream_map.size() || stream_map[in_index] < 0) {
            av_packet_unref(&pkt);
            continue;
        }

        AVStream* in_stream = input_ctx->streams[in_index];

        if (in_index == video_stream_index) {
            // 分片归属规则集中在 hlsClassifyVideoFrame，便于单元测试覆盖边界。
            const HlsVideoFrameAction frame_action = hlsClassifyVideoFrame(
                pkt.pts,
                (pkt.flags & AV_PKT_FLAG_KEY) != 0,
                start_pts,
                end_pts,
                video_started
            );

            if (frame_action == HlsVideoFrameAction::NextSegment) {
                // 一旦大于或等于分片结束时间，就停止读取，因为此时已经属于下一个分片。
                // 这样可以确保每个分片只包含当前分片的时间范围内的数据。
                av_packet_unref(&pkt);
                break;
            }

            if (frame_action != HlsVideoFrameAction::StartSegment &&
                frame_action != HlsVideoFrameAction::Write) {
                av_packet_unref(&pkt);
                continue;
            }

            if (frame_action == HlsVideoFrameAction::StartSegment) {
                video_started = true;
                const double delta =
                    (pkt.pts - start_pts) *
                    av_q2d(video_time_base);

                log(
                    "debug",
                    "Segment " + std::to_string(index) +
                    " actualStartPts=" + std::to_string(pkt.pts) +
                    ", targetStartPts=" + std::to_string(start_pts) +
                    ", startDelta=" + formatDuration(delta) +
                    ", pendingAudioPackets=" +
                    std::to_string(pending_audio_packets.size())
                );
            }

            // 首部 dts 处理：seek 后最先返回的几个视频包可能没有 dts，直接猜一个过早的
            // dts 会让 hls.js 判定分片解码时间线重叠并平移样本，Chrome 随之丢帧。
            // 先暂存这些包，等拿到第一个有效 dts（锚点）后按帧步进向前回填，再按顺序写出。
            if (leading_dts_phase) {
                const bool input_dts_valid = pkt.dts != AV_NOPTS_VALUE;
                if (!input_dts_valid) {
                    const size_t packet_bytes = static_cast<size_t>(std::max(0, pkt.size));
                    if (pending_leading_video.size() >= max_pending_leading_video_packets ||
                        pending_leading_video_bytes + packet_bytes > max_pending_leading_video_bytes) {
                        // 等待超过上限（异常容器几乎整段缺 dts）：放弃回填，退回 tracker 兜底，
                        // 当前包随后按普通路径写出。
                        const int flush_ret = flush_leading_video(kHlsNoPts, 0);
                        if (flush_ret < 0) {
                            ret = flush_ret;
                            av_packet_unref(&pkt);
                            goto cleanup;
                        }
                    } else {
                        AVPacket* cloned_packet = av_packet_clone(&pkt);
                        if (!cloned_packet) {
                            ret = AVERROR(ENOMEM);
                            err_msg = "Clone leading video packet failed";
                            av_packet_unref(&pkt);
                            goto cleanup;
                        }
                        pending_leading_video_bytes += packet_bytes;
                        pending_leading_video.emplace_back(cloned_packet);
                        av_packet_unref(&pkt);
                        continue;
                    }
                } else if (!pending_leading_video.empty()) {
                    // 找到锚点：把锚点 dts 和帧步进换算到输出流 time_base，回填暂存的首部包。
                    AVStream* video_out_stream = output_ctx->streams[stream_map[video_stream_index]];
                    const int64_t anchor_dts = av_rescale_q(
                        pkt.dts,
                        in_stream->time_base,
                        video_out_stream->time_base
                    );
                    int64_t frame_step = video_dts_tracker.frame_step;
                    if (pkt.duration > 0) {
                        const int64_t duration = av_rescale_q(
                            pkt.duration,
                            in_stream->time_base,
                            video_out_stream->time_base
                        );
                        if (duration > 0) {
                            frame_step = duration;
                        }
                    }
                    const int flush_ret = flush_leading_video(anchor_dts, frame_step);
                    if (flush_ret < 0) {
                        ret = flush_ret;
                        av_packet_unref(&pkt);
                        goto cleanup;
                    }
                } else {
                    // 首包本身已有有效 dts：沿用原路径，在写视频关键帧前先回放暂存音频。
                    if (frame_action == HlsVideoFrameAction::StartSegment) {
                        const int audio_ret = flush_pending_audio();
                        if (audio_ret < 0) {
                            ret = audio_ret;
                            av_packet_unref(&pkt);
                            goto cleanup;
                        }
                    }
                    leading_dts_phase = false;
                }
            }

            // 正常视频包，或首部等待结束后的当前包；显式回填只在 flush_leading_video 内完成。
            const int video_ret = write_video_packet(&pkt, kHlsNoPts);
            if (video_ret < 0) {
                ret = video_ret;
                av_packet_unref(&pkt);
                goto cleanup;
            }
            continue;
        }

        if (in_stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            // 分片起点确认前，或首部视频 dts 仍在等待锚点时，音频先暂存：前者是 seek
            // 退到上一关键帧的片段，后者要等起点和首部时间线确认后一起按读取顺序回放。
            if (!video_started || !pending_leading_video.empty()) {
                // seek 可能退到上一关键帧；只暂存位于当前分片起点及之后的音频，绝不把上一
                // 分片的音频带入当前分片。无时间戳 packet 无法安全判断归属，因此仍然丢弃。
                const int64_t packet_pts =
                    pkt.pts != AV_NOPTS_VALUE ? pkt.pts : pkt.dts;
                const int64_t audio_start_pts = av_rescale_q(
                    start_pts,
                    video_time_base,
                    in_stream->time_base
                );
                if (packet_pts != AV_NOPTS_VALUE && packet_pts >= audio_start_pts) {
                    if (pending_audio_packets.size() >= max_pending_audio_packets ||
                        pending_audio_bytes + static_cast<size_t>(std::max(0, pkt.size)) >
                            max_pending_audio_bytes) {
                        ret = AVERROR(ENOBUFS);
                        err_msg = "Pending audio while resolving segment video start exceeded safety limit";
                        av_packet_unref(&pkt);
                        goto cleanup;
                    }

                    AVPacket* cloned_packet = av_packet_clone(&pkt);
                    if (!cloned_packet) {
                        ret = AVERROR(ENOMEM);
                        err_msg = "Clone pending audio packet failed";
                        av_packet_unref(&pkt);
                        goto cleanup;
                    }
                    pending_audio_bytes += static_cast<size_t>(std::max(0, pkt.size));
                    pending_audio_packets.emplace_back(cloned_packet);
                }
                av_packet_unref(&pkt);
                continue;
            }

            // 非白名单音频保持输入时间基交给 decoder；白名单音频由统一辅助路径 remux。
            ret = write_audio_packet(&pkt);
            av_packet_unref(&pkt);
            if (ret < 0) {
                goto cleanup;
            }
            continue;
        }

        // 其余流不应该进入 TS：stream_map 已在创建输出流时过滤。
        av_packet_unref(&pkt);
    }

    // 分片读到结尾仍没等到首部 dts 锚点（如整段缺失 dts 或锚点之前就结束）：
    // 先补写暂存音频和视频，再进入 trailer，不能在 trailer 前丢弃已确认属于本段的包。
    if (!pending_leading_video.empty()) {
        const int flush_ret = flush_leading_video(kHlsNoPts, 0);
        if (flush_ret < 0) {
            ret = flush_ret;
            goto cleanup;
        }
    }
    // 结束 mux

    // 分片结束时依次排空 decoder、resampler、FIFO 和 AAC encoder。转码器可能补齐最后
    // 一个 AAC frame，这与 ffmpeg 的分段转码行为一致；所有 packet 仍通过 output_ctx
    // 交织写入，不能由额外音频线程并发写容器。
    for (auto& [input_index, transcoder] : audio_transcoders) {
        std::string audio_error;
        ret = transcoder->flush(output_ctx, audio_error);
        if (ret < 0) {
            err_msg =
                "Flush audio transcoder failed for stream " + std::to_string(input_index) +
                ", detail=" + audio_error;
            goto cleanup;
        }
    }

    // 写 trailer
    if (bsf) {
        // drain：通知 bsf “输入已经结束”，把过滤器内部缓存的尾部 packet 全部吐出来。
        // 有些过滤器会暂存数据等待上下文，不 drain 可能导致最后几个 packet 没被写进 ts。
        log("debug", "Draining bitstream filter for segment " + std::to_string(index));
        int bsf_ret = av_bsf_send_packet(bsf, nullptr);
        if (bsf_ret < 0 && bsf_ret != AVERROR_EOF) {
            ret = bsf_ret;
            err_msg = "Drain bitstream filter failed: " + ffError(bsf_ret);
            goto cleanup;
        }
        ret = drainBitstreamFilter(
            bsf,
            output_ctx,
            pkt,
            stream_map[video_stream_index],
            err_msg
        );
        if (ret < 0) {
            goto cleanup;
        }
    }

    if ((ret = av_write_trailer(output_ctx)) < 0) {
        err_msg = "Write trailer failed: " + std::to_string(ret);
        goto cleanup;
    }

    if (repaired_dts_count > 0 || skipped_dts_count > 0) {
        // 只输出修正/跳过次数：它反映该分片时间戳的异常程度，正常输入恒为 0。
        log(
            "debug",
            "Segment " + std::to_string(index) +
                " repaired video dts packets=" + std::to_string(repaired_dts_count) +
                ", skipped=" + std::to_string(skipped_dts_count)
        );
    }

    if (pb) {
        int size = avio_close_dyn_buf(pb, &buffer);
        pb = nullptr;
        if (size > 0 && buffer) {
            segment_data.assign(buffer, buffer + size);
            log(
                "info",
                "Generated TS segment " + std::to_string(index) +
                    ", bytes=" + std::to_string(segment_data.size())
            );
        }
    }

cleanup:
    // 所有资源释放集中在这里：output_ctx、动态 buffer、BSF、入池的 input_ctx。
    // 新增资源必须在同一段同步释放，并在函数开头声明、初始化为空——
    // goto 会跳过其后的初始化语句，句柄留在内层作用域就会漏掉。
    if (ret < 0 && !err_msg.empty()) {
        log("error", err_msg + ": " + ffError(ret));
    }
    // 失败路径可能停在持有 packet 引用的位置，这里统一归还，避免数据泄漏。
    av_packet_unref(&pkt);
    if (bsf) {
        av_bsf_free(&bsf);
    }
    if (output_ctx) {
        if (pb) {
            avio_close_dyn_buf(pb, &buffer);
            pb = nullptr;
        }
        avformat_free_context(output_ctx);
    }
    if (buffer) {
        av_freep(&buffer);
    }
    if (input_ctx) {
        this->releaseCtx(input_ctx);
        input_ctx = nullptr;
    }

    return segment_data;
}

bool Hls::setupBitstreamFilter(AVCodecID codec_id, AVStream* stream, AVBSFContext*& bsf) {
    // 选择是否需要 bsf。
    // MP4/MOV 中的 H.264/HEVC 通常是 length-prefixed 格式，MPEG-TS 中通常需要 Annex B 起始码格式。
    // h264_mp4toannexb/hevc_mp4toannexb 就是做这类“码流格式转换”，不是转码。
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
            // MPEG-2 Video 天然适合 TS，通常不需要额外 bsf。
            // MPEG2 在 TS 中通常不需要转换
            filter = nullptr;
            break;
        default:
            // 其他视频编码不在这里提前判死，让 FFmpeg 的 mpegts muxer 自己决定能否写入。
            return false;
    }

    if (!filter) {
        return false;
    }

    // 创建并初始化 bsf：把输入流 codecpar 和 time_base 告诉过滤器。
    int ret = av_bsf_alloc(filter, &bsf);
    if (ret < 0) {
        throw std::runtime_error("Failed to allocate bitstream filter: " + ffError(ret));
    }

    ret = avcodec_parameters_copy(bsf->par_in, stream->codecpar);
    if (ret < 0) {
        av_bsf_free(&bsf);
        throw std::runtime_error("Failed to copy codec parameters: " + ffError(ret));
    }

    bsf->time_base_in = stream->time_base;

    ret = av_bsf_init(bsf);
    if (ret < 0) {
        av_bsf_free(&bsf);
        throw std::runtime_error("Failed to initialize bitstream filter: " + ffError(ret));
    }

    return true;
}

std::string Hls::normalizeSubtitleText(AVSubtitleRect* rect) {
    // text 通常是纯文本字幕；ass 带样式/定位信息，需要进一步剥离成 WebVTT 能显示的文本。
    if (rect->text) {
        return rect->text;
    }
    if (rect->ass) {
        return parseAss(rect->ass);
    }
    return "";
}

std::string Hls::parseAss(const std::string& ass) {
    std::string result;
    // FFmpeg 解出的 ASS 可能是完整 Dialogue 行，也可能是去掉部分字段后的 event 文本。
    // ASS 文本字段前面有若干逗号分隔的属性，这里先定位真正的对白文本起点。
    size_t text_start = 0;
    int skip_commas = ass.rfind("Dialogue:", 0) == 0 ? 9 : 8;
    int seen_commas = 0;
    for (size_t i = 0; i < ass.size(); i++) {
        if (ass[i] == ',' && ++seen_commas == skip_commas) {
            text_start = i + 1;
            break;
        }
    }

    int comma_count = 8;
    bool is_brace = false;

    for (size_t i = text_start; i < ass.size(); i++) {
        char c = ass[i];

        // 文本前面固定九个逗号，保守处理添加非大括号内容判断
        if (comma_count < 8 && !is_brace) {
            if (c == ',') {
                comma_count++;
            }
            continue;
        }
        // ASS 中 {...} 是样式覆盖标签，例如颜色、字体、位置；WebVTT 这里先只保留可读文本。
        if (c == '{') {
            is_brace = true;
            continue;
        }
        if (c == '}') {
            is_brace = false;
            continue;
        }
        if (is_brace) {
            continue;
        }
        // ASS 的 \N/\n 表示换行，\h 表示硬空格；转成普通 WebVTT 文本。
        if (c == '\\' && i + 1 < ass.size()) {
            char next = ass[i + 1];
            if (next == 'N' || next == 'n') {
                result += '\n';
                i++;
                continue;
            }
            if (next == 'h') {
                result += ' ';
                i++;
                continue;
            }
        }
        result += c;
    }

    return result;
}

std::string Hls::createVTT(const SubtitleItem& item) {
    // WebVTT 的基本单元叫 cue，格式是“开始时间 --> 结束时间 + 文本”。
    double start_time = std::max(0.0, item.start_time);
    double end_time = std::max(0.0, item.end_time);

    if (end_time - start_time < 0.001) {
        end_time = start_time + 0.5; // 给最小显示时间
    }

    std::string text = item.text;

    std::ostringstream oss;
    oss << format_time(start_time) << " --> " << format_time(end_time) << "\n";

    text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
    // 防止多余空行
    if (!text.empty() && text.back() == '\n') {
        text.pop_back();
    }
    oss << text << "\n\n";

    return oss.str();
}

std::string Hls::format_time(double t) {
    // WebVTT 时间格式是 HH:MM:SS.mmm，这里先把秒数拆成时、分、秒、毫秒。
    int h = t / 3600;
    int m = (int(t) % 3600) / 60;
    int s = int(t) % 60;
    // 毫秒使用 round 四舍五入，避免 1.9996 被截断成 1.999 这种轻微误差。
    int ms = int(std::round((t - int(t)) * 1000));

    // round 后可能出现 1000ms，例如 1.9996 秒会变成 1 秒 + 1000ms。
    // WebVTT 不接受 00:00:01.1000，所以要把 1000ms 进位成下一秒。
    if (ms >= 1000) {
        ms -= 1000;
        s += 1;
        // 秒、分同理做进位，保证最终格式始终是合法的 HH:MM:SS.mmm。
        if (s >= 60) {
            s = 0;
            m += 1;
            if (m >= 60) {
                m = 0;
                h += 1;
            }
        }
    }

    // setfill/setw 用于补零，确保 1 秒输出为 00:00:01.000。
    std::ostringstream oss;
    oss << std::setfill('0')
        << std::setw(2) << h << ":"
        << std::setw(2) << m << ":"
        << std::setw(2) << s << "."
        << std::setw(3) << ms;
    return oss.str();
}

void Hls::log(const std::string& level, const std::string& message) const {
    // Hls 自身不直接写 stdout/stderr；如果 Node 侧传了 onLog，就把日志交给回调。
    // level 当前约定为 debug/info/warn/error，message 是可读文本。
    if (log_callback) {
        log_callback(level, message);
    }
}

void Hls::imageLog(void* opaque, const std::string& level, const std::string& message) {
    if (opaque) {
        static_cast<Hls*>(opaque)->log(level, message);
    }
}

AVFormatContext* Hls::acquireCtx() {
    std::unique_lock<std::mutex> lock(ctx_pool_mutex);

    // 条件变量用于“没有可用 context 且池已满”时睡眠等待。
    // wait 带谓词可以抵抗虚假唤醒：醒来后条件不满足会继续睡。
    pool_cv.wait(lock, [this] { return shutting_down || !ctx_pool.empty() || current_pool_size < pool_size; });

    if (shutting_down) {
        return nullptr;
    }

    // 优先复用空闲 context，避免每个 ts 请求都重新打开文件和探测流信息。
    if (!ctx_pool.empty()) {
        AVFormatContext* ctx = ctx_pool.back();
        ctx_pool.pop_back();
        log("debug", "Reusing input context from pool");
        return ctx;
    }

    // 池没满时才创建新 context；加计数后解锁，避免打开文件这种慢操作长时间占住互斥锁。
    current_pool_size++;

    lock.unlock();
    log("debug", "Opening new input context for pool");

    int ret;
    AVFormatContext* ctx = nullptr;

    if ((ret = avformat_open_input(&ctx, input_path.c_str(), nullptr, nullptr)) < 0) {
        {
            std::unique_lock<std::mutex> lock2(ctx_pool_mutex);
            current_pool_size--;
        }
        pool_cv.notify_one(); // 让其它线程重新判断条件
        log("error", "Failed to open input: " + ffError(ret));
        return nullptr;
    }

    if ((ret = avformat_find_stream_info(ctx, nullptr)) < 0) {
        {
            std::unique_lock<std::mutex> lock2(ctx_pool_mutex);
            current_pool_size--;
            avformat_close_input(&ctx);
        }
        pool_cv.notify_one();
        log("error", "Failed to find stream info: " + ffError(ret));
        return nullptr;
    }

    log("debug", "New input context opened");
    return ctx;
}

void Hls::releaseCtx(AVFormatContext* ctx) {
    if (!ctx) {
        return;
    }
    // 归还前 flush，清理 seek/read 后的内部缓存状态，下一次借出时更像一个干净的输入上下文。
    avformat_flush(ctx);
    {
        std::lock_guard<std::mutex> lock(ctx_pool_mutex);
        if (shutting_down) {
            avformat_close_input(&ctx);
            current_pool_size--;
        } else {
            ctx_pool.push_back(ctx);
            log("debug", "Returned input context to pool");
        }
    }
    pool_cv.notify_one();
}
