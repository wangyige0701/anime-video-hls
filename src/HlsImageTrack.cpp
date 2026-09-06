#include <HlsImageTrack.h>
#include <Hls.h>

extern "C" {
#include <libavfilter/avfilter.h>
#include <libavfilter/buffersink.h>
#include <libavfilter/buffersrc.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <array>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <stdexcept>

namespace {

std::string ffError(int ret) {
    char error[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(ret, error, sizeof(error));
    return std::string(error);
}

std::string formatDuration(double duration) {
    std::ostringstream stream;
    stream << std::fixed << std::setprecision(3) << duration;
    return stream.str();
}

uint32_t readBigEndian32(const uint8_t* data) {
    return
        (static_cast<uint32_t>(data[0]) << 24) |
        (static_cast<uint32_t>(data[1]) << 16) |
        (static_cast<uint32_t>(data[2]) << 8) |
        static_cast<uint32_t>(data[3]);
}

uint64_t readBigEndian64(const uint8_t* data) {
    return
        (static_cast<uint64_t>(readBigEndian32(data)) << 32) |
        readBigEndian32(data + 4);
}

struct Mp4Parts {
    std::vector<uint8_t> init;
    std::vector<uint8_t> media;
};

Mp4Parts splitMp4(const std::vector<uint8_t>& input) {
    Mp4Parts result;
    size_t offset = 0;
    bool media_started = false;

    // ISO BMFF box 使用大端长度字段。逐 box 解析可以正确处理 64 位长度，
    // 避免在 JPEG 二进制中按字符串搜索 moof/mdat 造成误切分。
    while (offset + 8 <= input.size()) {
        uint64_t box_size = readBigEndian32(input.data() + offset);
        size_t header_size = 8;
        if (box_size == 1) {
            if (offset + 16 > input.size()) {
                break;
            }
            box_size = readBigEndian64(input.data() + offset + 8);
            header_size = 16;
        } else if (box_size == 0) {
            box_size = input.size() - offset;
        }

        if (box_size < header_size || box_size > input.size() - offset) {
            break;
        }

        const char* type = reinterpret_cast<const char*>(input.data() + offset + 4);
        std::string box_type(type, 4);
        if (box_type == "moof") {
            media_started = true;
        }

        auto begin = input.begin() + static_cast<std::ptrdiff_t>(offset);
        auto end = begin + static_cast<std::ptrdiff_t>(box_size);
        if (media_started && (box_type == "moof" || box_type == "mdat" || box_type == "styp" || box_type == "sidx")) {
            result.media.insert(result.media.end(), begin, end);
        } else if (!media_started && (box_type == "ftyp" || box_type == "moov")) {
            result.init.insert(result.init.end(), begin, end);
        }
        offset += static_cast<size_t>(box_size);
    }
    return result;
}

bool isContainerBox(const std::string& type) {
    return type == "moov" || type == "trak" || type == "mdia" ||
        type == "minf" || type == "stbl";
}

bool patchMjpgSampleEntry(std::vector<uint8_t>& data, size_t begin, size_t end) {
    size_t offset = begin;
    while (offset + 8 <= end) {
        uint64_t box_size = readBigEndian32(data.data() + offset);
        size_t header_size = 8;
        if (box_size == 1) {
            if (offset + 16 > end) {
                return false;
            }
            box_size = readBigEndian64(data.data() + offset + 8);
            header_size = 16;
        } else if (box_size == 0) {
            box_size = end - offset;
        }
        if (box_size < header_size || box_size > end - offset) {
            return false;
        }

        std::string type(reinterpret_cast<const char*>(data.data() + offset + 4), 4);
        size_t box_end = offset + static_cast<size_t>(box_size);
        if (type == "stsd") {
            // stsd payload 是 version/flags、entry_count，随后是 sample entry box。
            // FFmpeg 的 MP4 muxer会把 MJPEG 标成 mp4v；hls.js 1.7 以 mjpg 识别图片轨道，
            // 两者都是 VisualSampleEntry，因此这里只修正 fourcc，不改变 box 布局和长度。
            size_t entry = offset + header_size + 8;
            if (entry + 8 <= box_end && readBigEndian32(data.data() + entry) >= 8) {
                std::memcpy(data.data() + entry + 4, "mjpg", 4);
                return true;
            }
        }
        if (isContainerBox(type) && patchMjpgSampleEntry(data, offset + header_size, box_end)) {
            return true;
        }
        offset = box_end;
    }
    return false;
}

struct OutputContext {
    AVFormatContext* format = nullptr;
    uint8_t* buffer = nullptr;

    ~OutputContext() {
        // 动态 AVIO buffer 可能在任意异常点仍挂在 format 上；统一在 RAII 析构中关闭并释放。
        // finishDynamicBuffer() 成功接管后会把两个指针清空，因此这里不会重复释放。
        if (format) {
            if (format->pb) {
                avio_close_dyn_buf(format->pb, &buffer);
                format->pb = nullptr;
            }
            avformat_free_context(format);
        }
        if (buffer) {
            av_free(buffer);
        }
    }
};

AVFormatContext* createImageMuxer(int width, int height, AVRational time_base) {
    AVFormatContext* output = nullptr;
    int ret = avformat_alloc_output_context2(&output, nullptr, "mp4", nullptr);
    if (ret < 0 || !output) {
        throw std::runtime_error("Failed to allocate image MP4 muxer: " + ffError(ret));
    }

    AVStream* stream = avformat_new_stream(output, nullptr);
    if (!stream) {
        avformat_free_context(output);
        throw std::runtime_error("Failed to create image MP4 stream");
    }
    stream->time_base = time_base;
    stream->codecpar->codec_type = AVMEDIA_TYPE_VIDEO;
    stream->codecpar->codec_id = AV_CODEC_ID_MJPEG;
    stream->codecpar->format = AV_PIX_FMT_YUVJ420P;
    stream->codecpar->width = width;
    stream->codecpar->height = height;
    stream->codecpar->color_range = AVCOL_RANGE_JPEG;

    // 图片轨道固定使用 90kHz 时间基，便于与 HLS 视频时间轴和 fMP4 sample duration 精确换算。
    return output;
}

std::vector<uint8_t> finishDynamicBuffer(OutputContext& output) {
    int size = avio_close_dyn_buf(output.format->pb, &output.buffer);
    output.format->pb = nullptr;
    if (size <= 0 || !output.buffer) {
        return {};
    }
    std::vector<uint8_t> result(output.buffer, output.buffer + size);
    av_free(output.buffer);
    output.buffer = nullptr;
    return result;
}

std::vector<uint8_t> muxJpeg(
    const std::vector<uint8_t>* jpeg,
    int width,
    int height,
    int64_t pts,
    int64_t duration,
    bool return_init
) {
    OutputContext output;
    output.format = createImageMuxer(width, height, AVRational{1, 90000});
    int ret = avio_open_dyn_buf(&output.format->pb);
    if (ret < 0) {
        throw std::runtime_error("Failed to open image MP4 memory buffer: " + ffError(ret));
    }

    AVDictionary* options = nullptr;
    // 同一封装函数同时生成 init 和 media：empty_moov 产生独立初始化信息，frag_custom
    // 让单个 JPEG packet 立即形成一个 fragment，最终再按顶层 box 拆成 init 或 moof+mdat。
    av_dict_set(&options, "movflags", "empty_moov+default_base_moof+frag_custom+skip_trailer", 0);
    ret = avformat_write_header(output.format, &options);
    av_dict_free(&options);
    if (ret < 0) {
        throw std::runtime_error("Failed to write image MP4 header: " + ffError(ret));
    }

    if (jpeg) {
        // 每个图片分片严格只写一个 JPEG key sample；静态图片没有重排，PTS 与 DTS 相同。
        AVPacket packet{};
        ret = av_new_packet(&packet, static_cast<int>(jpeg->size()));
        if (ret < 0) {
            throw std::runtime_error("Failed to allocate image packet: " + ffError(ret));
        }
        std::memcpy(packet.data, jpeg->data(), jpeg->size());
        packet.stream_index = 0;
        packet.pts = pts;
        packet.dts = pts;
        packet.duration = std::max<int64_t>(1, duration);
        packet.flags = AV_PKT_FLAG_KEY;
        packet.pos = -1;

        ret = av_interleaved_write_frame(output.format, &packet);
        av_packet_unref(&packet);
        if (ret < 0) {
            throw std::runtime_error("Failed to write image MP4 sample: " + ffError(ret));
        }
        ret = av_write_frame(output.format, nullptr);
        if (ret < 0) {
            throw std::runtime_error("Failed to flush image MP4 fragment: " + ffError(ret));
        }
    }

    ret = av_write_trailer(output.format);
    if (ret < 0) {
        throw std::runtime_error("Failed to finalize image MP4: " + ffError(ret));
    }

    Mp4Parts parts = splitMp4(finishDynamicBuffer(output));
    // FFmpeg 生成的 VisualSampleEntry fourcc 与 hls.js 约定不一致，只修补 init 中的标识；
    // media 保持标准 moof/mdat，mdat payload 就是完整 JPEG 字节。
    if (return_init && !patchMjpgSampleEntry(parts.init, 0, parts.init.size())) {
        throw std::runtime_error("Failed to mark image MP4 sample entry as mjpg");
    }
    return return_init ? std::move(parts.init) : std::move(parts.media);
}

struct FrameOwner {
    AVFrame* frame = av_frame_alloc();
    ~FrameOwner() { av_frame_free(&frame); }
};

AVFrame* scaleHardwareFrame(AVFrame* input, AVHWDeviceType device_type, int width, int height) {
    // 仅 CUDA/QSV 有当前实现验证过的硬件缩放链；其他后端返回 nullptr，
    // 由调用方下载原始硬件帧并使用 swscale，保证硬件能力不足时仍可生成图片。
    const char* scale_filter = nullptr;
    if (device_type == AV_HWDEVICE_TYPE_CUDA) {
        scale_filter = "scale_cuda";
    } else if (device_type == AV_HWDEVICE_TYPE_QSV) {
        scale_filter = "scale_qsv";
    } else {
        return nullptr;
    }

    AVFilterGraph* graph = avfilter_graph_alloc();
    AVFilterContext* source = nullptr;
    AVFilterContext* sink = nullptr;
    AVFilterInOut* inputs = nullptr;
    AVFilterInOut* outputs = nullptr;
    AVFrame* result = nullptr;

    if (!graph || !input->hw_frames_ctx) {
        goto cleanup;
    }

    {
        std::ostringstream args;
        args << "video_size=" << input->width << "x" << input->height
             << ":pix_fmt=" << input->format
             << ":time_base=1/90000:pixel_aspect=1/1";
        if (avfilter_graph_create_filter(
                &source,
                avfilter_get_by_name("buffer"),
                "in",
                args.str().c_str(),
                nullptr,
                graph) < 0 ||
            avfilter_graph_create_filter(
                &sink,
                avfilter_get_by_name("buffersink"),
                "out",
                nullptr,
                nullptr,
                graph) < 0) {
            goto cleanup;
        }
    }

    {
        AVBufferSrcParameters* parameters = av_buffersrc_parameters_alloc();
        if (!parameters) {
            goto cleanup;
        }
        parameters->format = input->format;
        parameters->width = input->width;
        parameters->height = input->height;
        parameters->hw_frames_ctx = av_buffer_ref(input->hw_frames_ctx);
        int ret = av_buffersrc_parameters_set(source, parameters);
        av_buffer_unref(&parameters->hw_frames_ctx);
        av_freep(&parameters);
        if (ret < 0) {
            goto cleanup;
        }
    }

    outputs = avfilter_inout_alloc();
    inputs = avfilter_inout_alloc();
    if (!outputs || !inputs) {
        goto cleanup;
    }
    outputs->name = av_strdup("in");
    outputs->filter_ctx = source;
    outputs->pad_idx = 0;
    outputs->next = nullptr;
    inputs->name = av_strdup("out");
    inputs->filter_ctx = sink;
    inputs->pad_idx = 0;
    inputs->next = nullptr;

    {
        std::ostringstream description;
        // 在设备上先缩到预览尺寸，再下载 NV12 小帧到 CPU，避免传输完整分辨率画面。
        description << scale_filter << "=w=" << width << ":h=" << height
                    << ":format=nv12,hwdownload,format=nv12";
        if (avfilter_graph_parse_ptr(graph, description.str().c_str(), &inputs, &outputs, nullptr) < 0 ||
            avfilter_graph_config(graph, nullptr) < 0 ||
            av_buffersrc_add_frame_flags(source, input, AV_BUFFERSRC_FLAG_KEEP_REF) < 0) {
            goto cleanup;
        }
    }

    result = av_frame_alloc();
    if (!result || av_buffersink_get_frame(sink, result) < 0) {
        av_frame_free(&result);
    }

cleanup:
    avfilter_inout_free(&inputs);
    avfilter_inout_free(&outputs);
    avfilter_graph_free(&graph);
    return result;
}

AVFrame* createPreviewFrame(AVFrame* decoded, AVHWDeviceType device_type, int output_width, int output_height) {
    if (!decoded || decoded->width <= 0 || decoded->height <= 0) {
        return nullptr;
    }

    double scale = std::min(
        output_width / static_cast<double>(decoded->width),
        output_height / static_cast<double>(decoded->height)
    );

    // YUV420 的宽高和摆放偏移必须为偶数；等比缩放后在固定 320x180 画布中居中补边。
    int fitted_width = std::max(2, static_cast<int>(decoded->width * scale) & ~1);
    int fitted_height = std::max(2, static_cast<int>(decoded->height * scale) & ~1);

    AVFrame* software_input = nullptr;
    bool owns_software_input = false;
    if (decoded->hw_frames_ctx) {
        // CUDA/QSV 先在 GPU 上缩小再下载，可显著减少 PCIe/共享内存传输量。
        // 其他硬件后端没有稳定的通用缩放过滤器时，才回退为下载原帧后由 swscale 处理。
        software_input = scaleHardwareFrame(decoded, device_type, fitted_width, fitted_height);
        if (!software_input) {
            software_input = av_frame_alloc();
            if (!software_input || av_hwframe_transfer_data(software_input, decoded, 0) < 0) {
                av_frame_free(&software_input);
                return nullptr;
            }
        }
        owns_software_input = true;
    } else {
        software_input = decoded;
    }

    AVFrame* output = av_frame_alloc();
    if (!output) {
        if (owns_software_input) {
            av_frame_free(&software_input);
        }
        return nullptr;
    }
    output->format = AV_PIX_FMT_YUVJ420P;
    output->width = output_width;
    output->height = output_height;
    output->color_range = AVCOL_RANGE_JPEG;
    if (av_frame_get_buffer(output, 32) < 0 || av_frame_make_writable(output) < 0) {
        av_frame_free(&output);
        if (owns_software_input) {
            av_frame_free(&software_input);
        }
        return nullptr;
    }

    // Y=0、U/V=128 表示黑色，先清空整张画布，再只把缩放结果写入居中区域。
    for (int y = 0; y < output_height; ++y) {
        std::memset(output->data[0] + y * output->linesize[0], 0, output_width);
    }
    for (int y = 0; y < output_height / 2; ++y) {
        std::memset(output->data[1] + y * output->linesize[1], 128, output_width / 2);
        std::memset(output->data[2] + y * output->linesize[2], 128, output_width / 2);
    }

    if (software_input->width != fitted_width || software_input->height != fitted_height) {
        fitted_width = std::max(2, fitted_width);
        fitted_height = std::max(2, fitted_height);
    }
    int offset_x = ((output_width - fitted_width) / 2) & ~1;
    int offset_y = ((output_height - fitted_height) / 2) & ~1;
    uint8_t* destination[4] = {
        output->data[0] + offset_y * output->linesize[0] + offset_x,
        output->data[1] + (offset_y / 2) * output->linesize[1] + offset_x / 2,
        output->data[2] + (offset_y / 2) * output->linesize[2] + offset_x / 2,
        nullptr,
    };

    SwsContext* scaler = sws_getContext(
        software_input->width,
        software_input->height,
        static_cast<AVPixelFormat>(software_input->format),
        fitted_width,
        fitted_height,
        AV_PIX_FMT_YUVJ420P,
        SWS_BILINEAR,
        nullptr,
        nullptr,
        nullptr
    );
    if (!scaler || sws_scale(
            scaler,
            software_input->data,
            software_input->linesize,
            0,
            software_input->height,
            destination,
            output->linesize) <= 0) {
        sws_freeContext(scaler);
        av_frame_free(&output);
        if (owns_software_input) {
            av_frame_free(&software_input);
        }
        return nullptr;
    }
    sws_freeContext(scaler);
    if (owns_software_input) {
        av_frame_free(&software_input);
    }
    return output;
}

std::vector<uint8_t> encodeJpegAtQuality(AVFrame* frame, int quality) {
    const AVCodec* encoder = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (!encoder) {
        throw std::runtime_error("MJPEG encoder is unavailable");
    }
    AVCodecContext* context = avcodec_alloc_context3(encoder);
    if (!context) {
        throw std::runtime_error("Failed to allocate MJPEG encoder context");
    }

    context->width = frame->width;
    context->height = frame->height;
    context->pix_fmt = AV_PIX_FMT_YUVJ420P;
    context->time_base = AVRational{1, 90000};
    context->color_range = AVCOL_RANGE_JPEG;
    context->flags |= AV_CODEC_FLAG_QSCALE;

    // FFmpeg MJPEG 的量化参数越小质量越高、体积通常越大；这里直接控制 qscale，
    // 使上层可以在不反复改变分辨率的前提下搜索满足字节上限的最高质量结果。
    context->global_quality = quality * FF_QP2LAMBDA;
    frame->quality = context->global_quality;
    frame->pts = 0;

    int ret = avcodec_open2(context, encoder, nullptr);
    if (ret < 0) {
        avcodec_free_context(&context);
        throw std::runtime_error("Failed to open MJPEG encoder: " + ffError(ret));
    }
    ret = avcodec_send_frame(context, frame);
    if (ret < 0) {
        avcodec_free_context(&context);
        throw std::runtime_error("Failed to send MJPEG frame: " + ffError(ret));
    }

    AVPacket packet{};
    ret = avcodec_receive_packet(context, &packet);
    if (ret == AVERROR(EAGAIN)) {
        avcodec_send_frame(context, nullptr);
        ret = avcodec_receive_packet(context, &packet);
    }
    if (ret < 0) {
        avcodec_free_context(&context);
        throw std::runtime_error("Failed to receive MJPEG packet: " + ffError(ret));
    }
    std::vector<uint8_t> result(packet.data, packet.data + packet.size);
    av_packet_unref(&packet);
    avcodec_free_context(&context);
    return result;
}

std::vector<uint8_t> encodeBoundedJpeg(AVFrame* frame, size_t max_bytes) {
    std::vector<uint8_t> best;
    int low = 2;
    int high = 31;

    // JPEG 大小随 qscale 总体单调下降，二分查找最小的可用 qscale，即限额内质量最高的候选。
    // 若最低质量仍超限则返回空，由调用方转换为明确的 50KB 错误。
    while (low <= high) {
        int quality = low + (high - low) / 2;
        std::vector<uint8_t> candidate = encodeJpegAtQuality(frame, quality);
        if (candidate.size() <= max_bytes) {
            best = std::move(candidate);
            high = quality - 1;
        } else {
            low = quality + 1;
        }
    }
    return best;
}

} // namespace

struct HlsImageTrack::DecoderSession {
    // 图片会话完整拥有输入和解码器，不借用 TS remux context；同一会话一次只服务一个任务。
    AVFormatContext* input = nullptr;
    AVCodecContext* decoder = nullptr;
    AVBufferRef* hardware_device = nullptr;
    AVHWDeviceType hardware_type = AV_HWDEVICE_TYPE_NONE;
    AVPixelFormat hardware_pixel_format = AV_PIX_FMT_NONE;

    ~DecoderSession() {
        // decoder 持有 hw_device_ctx 的引用，先释放 decoder 再释放会话保存的设备引用。
        avcodec_free_context(&decoder);
        av_buffer_unref(&hardware_device);
        avformat_close_input(&input);
    }
};

HlsImageTrack::HlsImageTrack(
    std::string input_path,
    std::string m3u8_name,
    int video_stream_index,
    AVRational video_time_base,
    std::vector<HlsSegment> segments,
    HlsImageConfig config,
    LogCallback log_callback,
    void* log_opaque
) :
    input_path(std::move(input_path)),
    m3u8_name(std::move(m3u8_name)),
    video_stream_index(video_stream_index),
    video_time_base(video_time_base),
    segments(std::move(segments)),
    config(config),
    log_callback(log_callback),
    log_opaque(log_opaque) {}

HlsImageTrack::~HlsImageTrack() = default;

std::string HlsImageTrack::masterTag() const {
    if (segments.empty()) {
        return {};
    }
    // master 声明必须使用配置画布尺寸；init 段和实际 JPEG 也读取同一 config，
    // 否则播放器会按错误分辨率解释图片轨道。
    return
        "#EXT-X-I-FRAME-STREAM-INF:BANDWIDTH=200000,CODECS=\"mjpg\",RESOLUTION=" +
        std::to_string(config.output_width) + "x" + std::to_string(config.output_height) +
        ",URI=\"" + m3u8_name + ".m3u8\"\n";
}

// Hls::image_m3u8() 转发到此处，按构造时固定的视频分片/配置快照生成图片 VOD playlist。
// 没有分片时返回空数据；非空文本首次生成后缓存，后续仅复制，不打开媒体或创建 decoder/图片线程。
std::vector<uint8_t> HlsImageTrack::playlist() const {
    // 生成与读取使用同一把锁，避免首次并发请求重复拼接或读到尚未构造完整的缓存。
    std::lock_guard<std::mutex> lock(playlist_mutex);
    if (!playlist_cache.empty()) {
        return playlist_cache;
    }
    if (segments.empty()) {
        return {};
    }
    // duration 已由视频整数 PTS 边界计算，单位为秒；这里只向上取整输出 TARGETDURATION，不反推 PTS。
    int target_duration = 1;
    for (const HlsSegment& segment : segments) {
        target_duration = std::max(target_duration, static_cast<int>(std::ceil(segment.duration)));
    }

    std::ostringstream stream;
    stream << "#EXTM3U\n"
           << "#EXT-X-VERSION:7\n"
           << "#EXT-X-TARGETDURATION:" << target_duration << "\n"
           << "#EXT-X-MEDIA-SEQUENCE:0\n"
           << "#EXT-X-PLAYLIST-TYPE:VOD\n"
           << "#EXT-X-I-FRAMES-ONLY\n"
           << "#EXT-X-MAP:URI=\"" << m3u8_name << "_init.mp4\"\n";

    // 图片 playlist 与 media playlist 逐项复用相同 index/duration，确保播放器按视频分片定位预览图。
    for (const HlsSegment& segment : segments) {
        stream << "#EXTINF:" << formatDuration(segment.duration) << ",\n"
               << segment.index << ".m4s\n";
    }
    stream << "#EXT-X-ENDLIST\n";
    std::string text = stream.str();
    // 整份文本拼接完成后才发布缓存；轨道快照不再变化，无需失效策略，按值返回也不暴露内部可变存储。
    playlist_cache.assign(text.begin(), text.end());
    return playlist_cache;
}

std::vector<uint8_t> HlsImageTrack::initSegment() {
    // 初始化段不包含 JPEG sample，首次请求生成后按值返回缓存；不会触发图片解码会话。
    std::lock_guard<std::mutex> lock(init_mutex);
    if (init_segment_cache.empty()) {
        init_segment_cache = buildInitSegment();
    }
    return init_segment_cache;
}

std::vector<uint8_t> HlsImageTrack::buildInitSegment() {
    // 初始化段不包含 sample，但其 MJPEG codecpar 必须写入配置尺寸，后续每个 m4s 才能与之匹配。
    std::vector<uint8_t> result = muxJpeg(
        nullptr,
        config.output_width,
        config.output_height,
        0,
        1,
        true
    );
    if (result.empty()) {
        throw std::runtime_error("Image MP4 init segment is empty");
    }
    return result;
}

std::unique_ptr<HlsImageTrack::DecoderSession> HlsImageTrack::createDecoderSession() {
    // 每个图片线程独立打开输入，避免 seek/读取状态与 TS remux 或其他图片任务相互干扰。
    auto session = std::make_unique<DecoderSession>();
    int ret = avformat_open_input(&session->input, input_path.c_str(), nullptr, nullptr);
    if (ret < 0) {
        throw std::runtime_error("Failed to open image input: " + ffError(ret));
    }
    ret = avformat_find_stream_info(session->input, nullptr);
    if (ret < 0) {
        throw std::runtime_error("Failed to read image input stream info: " + ffError(ret));
    }
    if (video_stream_index < 0 || video_stream_index >= static_cast<int>(session->input->nb_streams)) {
        throw std::runtime_error("Image video stream index is invalid");
    }

    AVStream* stream = session->input->streams[video_stream_index];
    const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!codec) {
        throw std::runtime_error("Image video decoder is unavailable");
    }

#ifdef _WIN32
    // 按平台运行时能力依次尝试硬件后端；候选设备或解码器初始化失败只跳过该后端。
    const std::array<AVHWDeviceType, 3> candidates = {
        AV_HWDEVICE_TYPE_QSV,
        AV_HWDEVICE_TYPE_CUDA,
        AV_HWDEVICE_TYPE_D3D11VA,
    };
#else
    const std::array<AVHWDeviceType, 3> candidates = {
        AV_HWDEVICE_TYPE_VAAPI,
        AV_HWDEVICE_TYPE_QSV,
        AV_HWDEVICE_TYPE_CUDA,
    };
#endif

    for (AVHWDeviceType type : candidates) {
        const AVCodecHWConfig* selected = nullptr;
        for (int i = 0; const AVCodecHWConfig* config = avcodec_get_hw_config(codec, i); ++i) {
            if (config->device_type == type && (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) {
                selected = config;
                break;
            }
        }
        if (!selected) {
            continue;
        }

        AVBufferRef* device = nullptr;
        if (av_hwdevice_ctx_create(&device, type, nullptr, nullptr, 0) < 0) {
            continue;
        }
        AVCodecContext* decoder = avcodec_alloc_context3(codec);
        if (!decoder || avcodec_parameters_to_context(decoder, stream->codecpar) < 0) {
            avcodec_free_context(&decoder);
            av_buffer_unref(&device);
            continue;
        }
        session->hardware_pixel_format = selected->pix_fmt;
        decoder->opaque = &session->hardware_pixel_format;

        // FFmpeg 可能同时提供软硬件像素格式；get_format 优先选择当前设备对应格式，
        // 若实际流不支持则退回 FFmpeg 提供的首选格式，让该 decoder 仍有机会打开。
        decoder->get_format = [](AVCodecContext* context, const AVPixelFormat* formats) {
            AVPixelFormat wanted = *static_cast<AVPixelFormat*>(context->opaque);
            for (const AVPixelFormat* current = formats; *current != AV_PIX_FMT_NONE; ++current) {
                if (*current == wanted) {
                    return wanted;
                }
            }
            return formats[0];
        };
        decoder->hw_device_ctx = av_buffer_ref(device);
        if (avcodec_open2(decoder, codec, nullptr) == 0) {
            session->decoder = decoder;
            session->hardware_device = device;
            session->hardware_type = type;
            log("info", "Image decoder uses hardware backend=" + std::string(av_hwdevice_get_type_name(type)));
            return session;
        }
        avcodec_free_context(&decoder);
        av_buffer_unref(&device);
    }

    // 所有硬件候选失败后重新创建纯软件 decoder；图片功能不能因 GPU 环境差异而不可用。
    session->hardware_pixel_format = AV_PIX_FMT_NONE;
    session->decoder = avcodec_alloc_context3(codec);
    if (!session->decoder ||
        avcodec_parameters_to_context(session->decoder, stream->codecpar) < 0 ||
        avcodec_open2(session->decoder, codec, nullptr) < 0) {
        throw std::runtime_error("Failed to open software image decoder");
    }
    log("info", "Image decoder uses software fallback");
    return session;
}

std::unique_ptr<HlsImageTrack::DecoderSession> HlsImageTrack::acquireDecoderSession() {
    std::lock_guard<std::mutex> lock(decoder_mutex);
    if (decoder_pool.empty()) {
        // 会话按真实并发懒创建，playlist/init 请求不会提前打开额外 demuxer 或硬件设备。
        return createDecoderSession();
    }
    std::unique_ptr<DecoderSession> session = std::move(decoder_pool.back());
    decoder_pool.pop_back();
    return session;
}

void HlsImageTrack::releaseDecoderSession(std::unique_ptr<DecoderSession> session) {
    if (!session) {
        return;
    }
    std::lock_guard<std::mutex> lock(decoder_mutex);
    decoder_pool.push_back(std::move(session));
}

HlsImageTrack::ImageBuffer HlsImageTrack::segment(int index) {
    if (index < 0 || index >= static_cast<int>(segments.size())) {
        return {};
    }

    {
        std::unique_lock<std::mutex> lock(cache_mutex);

        // 相同 index 只允许一个生成者；等待者被唤醒后必须重新查缓存，避免重复解码同一关键帧。
        while (generating.count(index)) {
            cache_cv.wait(lock);
        }
        auto cached = cache.find(index);
        if (cached != cache.end()) {
            // splice 只移动链表节点，不复制 m4s；链尾始终表示最近使用。
            lru.splice(lru.end(), lru, cached->second.lru_position);
            return cached->second.data;
        }
        generating.insert(index);
    }

    std::vector<uint8_t> result;
    std::unique_ptr<DecoderSession> session;
    try {
        session = acquireDecoderSession();
        result = generateSegment(index, *session);
        releaseDecoderSession(std::move(session));
    } catch (...) {
        // 失败也必须归还会话、清除 generating 并唤醒等待者，否则同 index 请求会永久阻塞。
        releaseDecoderSession(std::move(session));
        {
            std::lock_guard<std::mutex> lock(cache_mutex);
            generating.erase(index);
        }
        cache_cv.notify_all();
        throw;
    }

    ImageBuffer buffer;
    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        generating.erase(index);
        if (!result.empty()) {
            buffer = std::make_shared<const std::vector<uint8_t>>(std::move(result));
            insertCache(index, buffer);
        }
    }
    cache_cv.notify_all();
    return buffer;
}

std::vector<uint8_t> HlsImageTrack::generateSegment(int index, DecoderSession& session) {
    const HlsSegment& segment = segments[index];

    // start_pts/end_pts 均为视频流 time_base 下的整数 PTS。BACKWARD seek 可能落到更早关键帧，
    // 因此 seek 后只 flush decoder，并在读包循环中继续丢弃 start_pts 之前的数据。
    int ret = avformat_seek_file(
        session.input,
        video_stream_index,
        INT64_MIN,
        segment.start_pts,
        INT64_MAX,
        AVSEEK_FLAG_BACKWARD
    );
    if (ret < 0) {
        throw std::runtime_error("Failed to seek image keyframe: " + ffError(ret));
    }
    avcodec_flush_buffers(session.decoder);

    AVPacket packet{};
    FrameOwner decoded;
    AVFrame* preview = nullptr;
    bool target_started = false;

    auto receivePreview = [&]() {
        while (avcodec_receive_frame(session.decoder, decoded.frame) >= 0) {
            // best_effort_timestamp 统一处理解码重排后的帧时间；早于目标的帧不能成为当前段预览。
            int64_t frame_pts = decoded.frame->best_effort_timestamp;
            if (frame_pts == AV_NOPTS_VALUE || frame_pts >= segment.start_pts) {
                preview = createPreviewFrame(
                    decoded.frame,
                    session.hardware_type,
                    config.output_width,
                    config.output_height
                );
                return;
            }
            av_frame_unref(decoded.frame);
        }
    };

    // 图片轨道与 TS 共用 [start_pts, end_pts) 边界。end_pts 对应下一段起始关键帧，
    // 因此每段只取 start_pts 关键帧，不能把结束关键帧重复归入当前段。
    while (!preview) {
        ret = av_read_frame(session.input, &packet);
        if (ret < 0) {
            break;
        }
        if (packet.stream_index != video_stream_index || packet.pts == AV_NOPTS_VALUE) {
            av_packet_unref(&packet);
            continue;
        }
        if (packet.pts >= segment.end_pts) {
            av_packet_unref(&packet);
            break;
        }
        if (!target_started) {
            if (packet.pts < segment.start_pts || !(packet.flags & AV_PKT_FLAG_KEY)) {
                av_packet_unref(&packet);
                continue;
            }
            target_started = true;
        }

        ret = avcodec_send_packet(session.decoder, &packet);
        av_packet_unref(&packet);
        if (ret < 0 && ret != AVERROR(EAGAIN)) {
            continue;
        }
        receivePreview();
    }

    // 极短分片或文件尾可能让目标关键帧仍停留在解码器内部，drain 后再取一次，
    // 但不向解码器送入 end_pts（下一分片）的关键帧。
    if (!preview && target_started && avcodec_send_packet(session.decoder, nullptr) >= 0) {
        receivePreview();
    }

    if (!preview) {
        throw std::runtime_error("Failed to decode image for segment " + std::to_string(index));
    }
    std::vector<uint8_t> jpeg;
    try {
        // 先限制 JPEG payload，为后续 moof/mdat box 留出空间；该上限已在 Node 构造阶段验证可传给 FFmpeg int 长度接口。
        jpeg = encodeBoundedJpeg(preview, config.max_jpeg_bytes);
    } catch (...) {
        av_frame_free(&preview);
        throw;
    }
    av_frame_free(&preview);
    if (jpeg.empty()) {
        throw std::runtime_error(
            "Image cannot be compressed below the configured JPEG byte limit for segment " +
            std::to_string(index)
        );
    }

    int64_t relative_pts = segment.start_pts - segments.front().start_pts;

    // sample PTS/duration 直接从整数视频 PTS 转到 90kHz，不经过 double duration，
    // 保持图片轨道与视频分片边界精确一致，并让首个图片 sample 从轨道时间 0 开始。
    int64_t sample_pts = av_rescale_q(relative_pts, video_time_base, AVRational{1, 90000});
    int64_t sample_duration = av_rescale_q(
        segment.end_pts - segment.start_pts,
        video_time_base,
        AVRational{1, 90000}
    );
    std::vector<uint8_t> result = muxJpeg(
        &jpeg,
        config.output_width,
        config.output_height,
        sample_pts,
        sample_duration,
        false
    );
    // JPEG 合格不代表完整 fMP4 合格，封装后必须再按 max_segment_bytes 做最终硬检查。
    if (result.empty() || result.size() > config.max_segment_bytes) {
        throw std::runtime_error(
            "Image MP4 exceeds the configured segment byte limit for segment " + std::to_string(index) +
            ", bytes=" + std::to_string(result.size())
        );
    }
    log(
        "debug",
        "Generated image segment " + std::to_string(index) +
        ", targetPts=" + std::to_string(segment.start_pts) +
        ", bytes=" + std::to_string(result.size())
    );
    return result;
}

void HlsImageTrack::insertCache(int index, ImageBuffer data) {
    // 缓存完整 m4s 而非解码帧，并按总字节数限制内存；调用方已持有 cache_mutex。
    // Node 构造校验保证 max_cache_bytes >= max_segment_bytes，因此单个合法分片一定可进入空缓存；
    // 使用减法比较而不是 cache_bytes + data.size()，避免容量接近 size_t 上限时发生加法溢出。
    while (!lru.empty() && data->size() > config.max_cache_bytes - cache_bytes) {
        int evicted_index = lru.front();
        lru.pop_front();
        auto evicted = cache.find(evicted_index);
        if (evicted != cache.end()) {
            cache_bytes -= evicted->second.data->size();
            cache.erase(evicted);
        }
    }
    lru.push_back(index);
    cache_bytes += data->size();
    cache[index] = CacheEntry{std::move(data), std::prev(lru.end())};
}

void HlsImageTrack::log(const std::string& level, const std::string& message) const {
    if (log_callback) {
        log_callback(log_opaque, level, message);
    }
}
