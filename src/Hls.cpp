// Hls.cpp

#include <Hls.h>

namespace {

std::string ffError(int ret) {
    char err[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(ret, err, sizeof(err));
    return std::string(err);
}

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
            return false;
    }
}

bool shouldMuxToTs(const AVCodecParameters* codecpar, bool is_primary_video) {
    if (!codecpar) {
        return false;
    }

    if (codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
        return is_primary_video;
    }

    if (codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
        return isTsAudioCodec(codecpar->codec_id);
    }

    return false;
}

void copyStreamProperties(AVStream* out_stream, AVStream* in_stream) {
    out_stream->time_base = in_stream->time_base;
    out_stream->avg_frame_rate = in_stream->avg_frame_rate;
    out_stream->r_frame_rate = in_stream->r_frame_rate;
    out_stream->sample_aspect_ratio = in_stream->sample_aspect_ratio;
    out_stream->start_time = AV_NOPTS_VALUE;
    av_dict_copy(&out_stream->metadata, in_stream->metadata, 0);
}

double subtitleTimeBase(AVStream* st, int64_t pts) {
    if (!st || pts == AV_NOPTS_VALUE) {
        return 0;
    }
    return pts * av_q2d(st->time_base);
}

}

Hls::Hls(
    const std::string& input_path,
    int segment_duration,
    std::string media_m3u8_name,
    std::string subtitle_m3u8_name
) : input_path(input_path), media_m3u8_name(media_m3u8_name), subtitle_m3u8_name(subtitle_m3u8_name) {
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

    // 字幕处理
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
        }
    }

    // 为每个字幕流创建 decoder
    std::unordered_map<int, AVCodecContext*> subtitle_decoders;
    for (int idx : subtitle_streams) {
        AVStream* st = input_ctx->streams[idx];
        const AVCodec* dec = avcodec_find_decoder(st->codecpar->codec_id);
        if (!dec) {
            continue;
        }
        AVCodecContext* ctx = avcodec_alloc_context3(dec);
        if (!ctx) {
            continue;
        }
        if (avcodec_parameters_to_context(ctx, st->codecpar) < 0) {
            avcodec_free_context(&ctx);
            continue;
        }
        if (avcodec_open2(ctx, dec, NULL) < 0) {
            avcodec_free_context(&ctx);
            continue;
        }
        subtitle_decoders[idx] = ctx;
    }

    AVPacket pkt{};

    // deque 删元素复杂度低
    std::unordered_map<int, std::deque<SubtitleItem>> subtitle_items;
    std::unordered_map<std::string, int> repeat_check;
    double last_segment_time = 0;

    while (av_read_frame(input_ctx, &pkt) >= 0) {
        if (subtitle_decoders.count(pkt.stream_index)) {
            // 提取字幕信息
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

            double packet_start = subtitleTimeBase(st, pts);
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

            avsubtitle_free(&sub);
            av_packet_unref(&pkt);
            continue;
        }

        // 后续处理视频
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

    // 字幕整理
    for (auto& [stream_index, items] : subtitle_items) {
        int segment_index = 0;
        if (!subtitle_tracks.count(stream_index)) {
            continue;
        }

        SubtitleTrack& track = subtitle_tracks[stream_index];
        while (segment_index < segments.size()) {
            HlsSegment seg = segments[segment_index];
            double seg_start_time = seg.start_time;
            double seg_end_time = seg.start_time + seg.duration;

            segment_index++;

            // 分片数据写入
            SubtitleSegment subtitle_segment;
            subtitle_segment.start_time = seg.start_time;
            subtitle_segment.duration = seg.duration;
            subtitle_segment.index = seg.index;

            std::ostringstream oss;
            bool has_content = false;
            std::deque<SubtitleItem> next_items;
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

    releaseCtx(input_ctx);
}

Hls::~Hls() {
    std::vector<AVFormatContext*> ctx_pool_copy;
    {
        // 防止析构死锁
        std::lock_guard<std::mutex> lock(ctx_pool_mutex);
        shutting_down = true;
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

    std::string auto_select_lang;
    bool is_first = true;
    bool is_setting = false;

    for (auto& [_, track] : subtitle_tracks) {
        if (matchCn(track.language)) {
            auto_select_lang = track.language;
            break;
        }
    }

    // 字幕轨道
    for (auto& [stream_index, track] : subtitle_tracks) {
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
        char buf[32];
        snprintf(buf, sizeof(buf), "%.3f", seg.duration);
        oss << "#EXTINF:" << buf << ",\n";
        oss << std::to_string(seg.index) + ".ts\n";
    }

    oss << "#EXT-X-ENDLIST\n";

    std::string str = oss.str();
    m3u8_cache = std::vector<uint8_t>(str.begin(), str.end());

    return m3u8_cache;
}

std::vector<uint8_t> Hls::ts(int index) {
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
        char buf[32];
        snprintf(buf, sizeof(buf), "%.3f", seg.duration);
        oss << "#EXTINF:" << buf << ",\n";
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

std::vector<uint8_t> Hls::generateSegment(int index) {
    std::vector<uint8_t> segment_data;

    if (index < 0 || index >= segments.size()) {
        return segment_data;
    }

    int ret = 0;
    std::string err_msg;

    // 管理资源
    AVFormatContext* input_ctx = acquireCtx();
    if (!input_ctx) {
        av_log(nullptr, AV_LOG_ERROR, "Failed to acquire input context\n");
        return segment_data;
    }

    AVFormatContext* output_ctx = nullptr;
    AVIOContext* pb = nullptr;
    AVBSFContext* bsf = nullptr;
    // 获取内存 buffer
    uint8_t* buffer = nullptr;
    AVDictionary* opts = nullptr;

    HlsSegment& seg = segments[index];
    int64_t start_pts = seg.start_pts;
    int64_t end_pts = seg.end_pts;

    int stream_index = 0;
    std::vector<int> stream_map(input_ctx->nb_streams, -1);

    AVPacket pkt{};
    bool video_started = false;
    std::vector<int64_t> last_dts(input_ctx->nb_streams, AV_NOPTS_VALUE);/** 每个流都有对应的 last_dts */

    // seek 到目标时间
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
    avformat_flush(input_ctx);

    // 创建输出 ts 容器
    if ((ret = avformat_alloc_output_context2(&output_ctx, nullptr, "mpegts", nullptr)) < 0) {
        err_msg = "Alloc output context failed: " + std::to_string(ret);
        goto cleanup;
    }

    // 创建输出流
    for (unsigned int i = 0; i < input_ctx->nb_streams; i++) {
        AVStream* in_stream = input_ctx->streams[i];
        AVCodecParameters* codecpar = in_stream->codecpar;

        if (!shouldMuxToTs(codecpar, i == (unsigned int) video_stream_index)) {
            continue;
        }

        AVStream* out_stream = avformat_new_stream(output_ctx, nullptr);
        if (!out_stream) {
            ret = -1;
            err_msg = "Create output stream failed: " + std::to_string(ret);
            goto cleanup;
        }

        if ((ret = avcodec_parameters_copy(out_stream->codecpar, codecpar)) < 0) {
            err_msg = "Copy codec parameters failed: " + std::to_string(ret);
            goto cleanup;
        }

        // 创建输出流时，设置时间基与输入流相同
        copyStreamProperties(out_stream, in_stream);
        stream_map[i] = stream_index++;
    }

    // 内存 IO
    if ((ret = avio_open_dyn_buf(&pb)) < 0) {
        err_msg = "Open dynamic buffer failed: " + std::to_string(ret);
        goto cleanup;
    }
    output_ctx->pb = pb;

    // 关键参数：
    // - mpegts_flags=resend_headers：确保每个切片都包含完整的 header
    av_dict_set(&opts, "mpegts_flags", "resend_headers+initial_discontinuity", 0); // 保证任意切片都能独立播放，initial_discontinuity 表示时间戳可能不连续
    // - 独立分片不需要 muxer 做长时间缓存
    // - 前端按需请求
    // - 减少首帧延迟
    av_dict_set(&opts, "muxdelay", "0", 0); // 控制 muxer 缓冲数据的时间，0 表示尽快写 packet
    av_dict_set(&opts, "muxpreload", "0", 0); // 控制 muxer 在开始写之前预加载多少数据，0 表示立刻开始写
    // av_dict_set(&opts, "mpegts_copyts", "1", 0); // 使用输入的时间戳，不做调整

    // 写 header
    if ((ret = avformat_write_header(output_ctx, &opts)) < 0) {
        av_dict_free(&opts);
        err_msg = "Write header failed: " + std::to_string(ret);
        goto cleanup;
    }
    av_dict_free(&opts);

    try {
        setupBitstreamFilter(
            input_ctx->streams[video_stream_index]->codecpar->codec_id,
            input_ctx->streams[video_stream_index], bsf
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

        if (!video_started && in_index != video_stream_index) {
            av_packet_unref(&pkt);
            continue;
        }

        AVStream* in_stream = input_ctx->streams[in_index];
        AVStream* out_stream = output_ctx->streams[stream_map[in_index]];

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

        // 取对应流的 last_dts
        int64_t& last_t = last_dts[in_index];

        av_packet_rescale_ts(&pkt, in_stream->time_base, out_stream->time_base);

        if (pkt.dts == AV_NOPTS_VALUE && pkt.pts != AV_NOPTS_VALUE) {
            pkt.dts = pkt.pts;
        }

        if (pkt.dts != AV_NOPTS_VALUE && pkt.pts != AV_NOPTS_VALUE && pkt.dts > pkt.pts) {
            pkt.pts =
                pkt.dts = pkt.pts + pkt.dts + last_t + 1
                - FFMIN3(pkt.pts, pkt.dts, last_t + 1)
                - FFMAX3(pkt.pts, pkt.dts, last_t + 1);
        }

        AVCodecParameters* codecpar = in_stream->codecpar;
        if ((codecpar->codec_type == AVMEDIA_TYPE_AUDIO || codecpar->codec_type == AVMEDIA_TYPE_VIDEO || codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) &&
            pkt.dts != AV_NOPTS_VALUE &&
            last_t != AV_NOPTS_VALUE
        ) {
            int64_t max = last_t + !(output_ctx->oformat->flags & AVFMT_TS_NONSTRICT);
            if (pkt.dts < max) {
                if (pkt.pts >= pkt.dts) {
                    pkt.pts = FFMAX(pkt.pts, max);
                }
                pkt.dts = max;
            }
        }

        last_t = pkt.dts;

        pkt.stream_index = stream_map[in_index];

        pkt.pos = -1;

        if (bsf && in_index == video_stream_index) {
            // pkt becomes owned by bsf
            // send_packet 后不应该再 unref 原 packet
            if (av_bsf_send_packet(bsf, &pkt) < 0) {
                av_packet_unref(&pkt);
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
    if (bsf) {
        av_bsf_send_packet(bsf, nullptr);
        while (av_bsf_receive_packet(bsf, &pkt) == 0) {
            pkt.stream_index = stream_map[video_stream_index];
            if (av_interleaved_write_frame(output_ctx, &pkt) < 0) {
                av_packet_unref(&pkt);
                break;
            }
            av_packet_unref(&pkt);
        }
    }

    if ((ret = av_write_trailer(output_ctx)) < 0) {
        err_msg = "Write trailer failed: " + std::to_string(ret);
        goto cleanup;
    }

    if (pb) {
        int size = avio_close_dyn_buf(pb, &buffer);
        pb = nullptr;
        if (size > 0 && buffer) {
            segment_data.assign(buffer, buffer + size);
        }
    }

cleanup:
    if (ret < 0 && !err_msg.empty()) {
        av_log(nullptr, AV_LOG_ERROR, "Error %s: %s\n", err_msg.c_str(), av_err2str(ret));
    }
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
            return false;
    }

    if (!filter) {
        return false;
    }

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
    int h = t / 3600;
    int m = (int(t) % 3600) / 60;
    int s = int(t) % 60;
    int ms = int(std::round((t - int(t)) * 1000));

    char buf[64];
    sprintf(buf, "%02d:%02d:%02d.%03d", h, m, s, ms);
    return std::string(buf);
}

AVFormatContext* Hls::acquireCtx() {
    std::unique_lock<std::mutex> lock(ctx_pool_mutex);

    pool_cv.wait(lock, [this] { return shutting_down || !ctx_pool.empty() || current_pool_size < pool_size; });

    if (shutting_down) {
        return nullptr;
    }

    if (!ctx_pool.empty()) {
        AVFormatContext* ctx = ctx_pool.back();
        ctx_pool.pop_back();
        return ctx;
    }

    current_pool_size++;

    lock.unlock();

    int ret;
    AVFormatContext* ctx = nullptr;

    if ((ret = avformat_open_input(&ctx, input_path.c_str(), nullptr, nullptr)) < 0) {
        {
            std::unique_lock<std::mutex> lock2(ctx_pool_mutex);
            current_pool_size--;
        }
        pool_cv.notify_one(); // 让其它线程重新判断条件
        av_log(nullptr, AV_LOG_ERROR, "Failed to open input: %s\n", av_err2str(ret));
        return nullptr;
    }

    if ((ret = avformat_find_stream_info(ctx, nullptr)) < 0) {
        {
            std::unique_lock<std::mutex> lock2(ctx_pool_mutex);
            current_pool_size--;
            avformat_close_input(&ctx);
        }
        pool_cv.notify_one();
        av_log(nullptr, AV_LOG_ERROR, "Failed to find stream info: %s\n", av_err2str(ret));
        return nullptr;
    }

    return ctx;
}

void Hls::releaseCtx(AVFormatContext* ctx) {
    if (!ctx) {
        return;
    }
    avformat_flush(ctx);
    {
        std::lock_guard<std::mutex> lock(ctx_pool_mutex);
        if (shutting_down) {
            avformat_close_input(&ctx);
            current_pool_size--;
        } else {
            ctx_pool.push_back(ctx);
        }
    }
    pool_cv.notify_one();
}
