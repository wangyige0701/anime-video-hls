#include <HlsAudioTranscoder.h>

extern "C" {
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/samplefmt.h>
}

#include <algorithm>
#include <cmath>
#include <limits>

namespace {

std::string ffError(int result) {
    char message[AV_ERROR_MAX_STRING_SIZE] = { 0 };
    av_strerror(result, message, sizeof(message));
    return std::string(message);
}

void setError(std::string& error, const std::string& operation, int result) {
    error = operation + ": " + ffError(result);
}

int chooseSampleRate(const AVCodec* encoder, int input_sample_rate) {
    const int fallback = input_sample_rate > 0 ? input_sample_rate : 48000;
    const void* configs = nullptr;
    int config_count = 0;
    if (avcodec_get_supported_config(
            nullptr,
            encoder,
            AV_CODEC_CONFIG_SAMPLE_RATE,
            0,
            &configs,
            &config_count
        ) < 0 || !configs || config_count <= 0) {
        return fallback;
    }

    const int* sample_rates = static_cast<const int*>(configs);
    int selected = sample_rates[0];
    int difference = std::abs(selected - fallback);
    for (int index = 0; index < config_count; index++) {
        if (sample_rates[index] == fallback) {
            return fallback;
        }
        const int candidate_difference = std::abs(sample_rates[index] - fallback);
        if (candidate_difference < difference) {
            selected = sample_rates[index];
            difference = candidate_difference;
        }
    }
    return selected;
}

AVSampleFormat chooseSampleFormat(const AVCodec* encoder) {
    const void* configs = nullptr;
    int config_count = 0;
    if (avcodec_get_supported_config(
            nullptr,
            encoder,
            AV_CODEC_CONFIG_SAMPLE_FORMAT,
            0,
            &configs,
            &config_count
        ) < 0 || !configs || config_count <= 0) {
        return AV_SAMPLE_FMT_FLTP;
    }
    return static_cast<const AVSampleFormat*>(configs)[0];
}

int chooseChannelLayout(
    const AVCodec* encoder,
    const AVChannelLayout& input_layout,
    AVChannelLayout& output_layout
) {
    const void* configs = nullptr;
    int config_count = 0;
    int result = avcodec_get_supported_config(
        nullptr,
        encoder,
        AV_CODEC_CONFIG_CHANNEL_LAYOUT,
        0,
        &configs,
        &config_count
    );
    if (result < 0 || !configs || config_count <= 0) {
        return av_channel_layout_copy(&output_layout, &input_layout);
    }

    const AVChannelLayout* layouts = static_cast<const AVChannelLayout*>(configs);
    for (int index = 0; index < config_count; index++) {
        if (av_channel_layout_compare(&layouts[index], &input_layout) == 0) {
            return av_channel_layout_copy(&output_layout, &layouts[index]);
        }
    }

    const int preferred_channels = input_layout.nb_channels <= 1 ? 1 : 2;
    for (int index = 0; index < config_count; index++) {
        if (layouts[index].nb_channels == preferred_channels) {
            return av_channel_layout_copy(&output_layout, &layouts[index]);
        }
    }
    return av_channel_layout_copy(&output_layout, &layouts[0]);
}

int64_t chooseBitRate(int channels) {
    if (channels <= 1) {
        return 128000;
    }
    if (channels == 2) {
        return 192000;
    }
    return std::min<int64_t>(512000, static_cast<int64_t>(channels) * 64000);
}

AVFrame* allocateAudioFrame(const AVCodecContext* encoder, int sample_count, std::string& error) {
    AVFrame* frame = av_frame_alloc();
    if (!frame) {
        error = "Allocate AAC frame failed";
        return nullptr;
    }

    frame->format = encoder->sample_fmt;
    frame->sample_rate = encoder->sample_rate;
    frame->nb_samples = sample_count;
    int result = av_channel_layout_copy(&frame->ch_layout, &encoder->ch_layout);
    if (result < 0) {
        setError(error, "Copy AAC channel layout failed", result);
        av_frame_free(&frame);
        return nullptr;
    }
    result = av_frame_get_buffer(frame, 0);
    if (result < 0) {
        setError(error, "Allocate AAC frame buffer failed", result);
        av_frame_free(&frame);
        return nullptr;
    }
    return frame;
}

}

HlsAudioTranscoder::HlsAudioTranscoder(
    AVStream* input_stream,
    AVStream* output_stream,
    int output_stream_index
) : input_stream_(input_stream), output_stream_(output_stream), output_stream_index_(output_stream_index) {}

std::unique_ptr<HlsAudioTranscoder> HlsAudioTranscoder::create(
    AVStream* input_stream,
    AVStream* output_stream,
    int output_stream_index,
    std::string& error
) {
    std::unique_ptr<HlsAudioTranscoder> transcoder(
        new HlsAudioTranscoder(input_stream, output_stream, output_stream_index)
    );
    if (transcoder->initialize(error) < 0) {
        return nullptr;
    }
    return transcoder;
}

HlsAudioTranscoder::~HlsAudioTranscoder() {
    av_audio_fifo_free(fifo_);
    swr_free(&resampler_);
    avcodec_free_context(&encoder_);
    avcodec_free_context(&decoder_);
}

int HlsAudioTranscoder::initialize(std::string& error) {
    if (!input_stream_ || !input_stream_->codecpar || !output_stream_) {
        error = "Invalid audio stream for AAC transcoding";
        return AVERROR(EINVAL);
    }

    const AVCodec* decoder = avcodec_find_decoder(input_stream_->codecpar->codec_id);
    if (!decoder) {
        error = "Audio decoder not found";
        return AVERROR_DECODER_NOT_FOUND;
    }
    decoder_ = avcodec_alloc_context3(decoder);
    if (!decoder_) {
        error = "Allocate audio decoder failed";
        return AVERROR(ENOMEM);
    }

    int result = avcodec_parameters_to_context(decoder_, input_stream_->codecpar);
    if (result < 0) {
        setError(error, "Copy audio decoder parameters failed", result);
        return result;
    }
    decoder_->pkt_timebase = input_stream_->time_base;
    result = avcodec_open2(decoder_, decoder, nullptr);
    if (result < 0) {
        setError(error, "Open audio decoder failed", result);
        return result;
    }
    if (decoder_->sample_rate <= 0 || decoder_->sample_fmt == AV_SAMPLE_FMT_NONE) {
        error = "Audio decoder returned invalid sample format";
        return AVERROR(EINVAL);
    }
    if (decoder_->ch_layout.nb_channels <= 0) {
        av_channel_layout_default(&decoder_->ch_layout, 2);
    }

    const AVCodec* encoder = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (!encoder) {
        error = "AAC encoder not found";
        return AVERROR_ENCODER_NOT_FOUND;
    }
    encoder_ = avcodec_alloc_context3(encoder);
    if (!encoder_) {
        error = "Allocate AAC encoder failed";
        return AVERROR(ENOMEM);
    }

    encoder_->sample_rate = chooseSampleRate(encoder, decoder_->sample_rate);
    encoder_->sample_fmt = chooseSampleFormat(encoder);
    result = chooseChannelLayout(encoder, decoder_->ch_layout, encoder_->ch_layout);
    if (result < 0) {
        setError(error, "Select AAC channel layout failed", result);
        return result;
    }
    encoder_->time_base = AVRational{ 1, encoder_->sample_rate };
    encoder_->bit_rate = chooseBitRate(encoder_->ch_layout.nb_channels);
    encoder_->profile = AV_PROFILE_AAC_LOW;

    result = avcodec_open2(encoder_, encoder, nullptr);
    if (result < 0) {
        setError(error, "Open AAC encoder failed", result);
        return result;
    }

    result = avcodec_parameters_from_context(output_stream_->codecpar, encoder_);
    if (result < 0) {
        setError(error, "Copy AAC encoder parameters failed", result);
        return result;
    }
    output_stream_->time_base = encoder_->time_base;
    output_stream_->disposition = input_stream_->disposition;
    av_dict_copy(&output_stream_->metadata, input_stream_->metadata, 0);

    // 非白名单音频在当前分片 Worker 内完成格式和采样率转换；输出布局可能因 AAC
    // 不支持源布局而回退到同声道数或双声道，不能把输入 frame 直接送入编码器。
    result = swr_alloc_set_opts2(
        &resampler_,
        &encoder_->ch_layout,
        encoder_->sample_fmt,
        encoder_->sample_rate,
        &decoder_->ch_layout,
        decoder_->sample_fmt,
        decoder_->sample_rate,
        0,
        nullptr
    );
    if (result < 0 || !resampler_) {
        setError(error, "Create audio resampler failed", result < 0 ? result : AVERROR(ENOMEM));
        return result < 0 ? result : AVERROR(ENOMEM);
    }
    result = swr_init(resampler_);
    if (result < 0) {
        setError(error, "Initialize audio resampler failed", result);
        return result;
    }

    fifo_ = av_audio_fifo_alloc(
        encoder_->sample_fmt,
        encoder_->ch_layout.nb_channels,
        std::max(1, encoder_->frame_size)
    );
    if (!fifo_) {
        error = "Allocate audio FIFO failed";
        return AVERROR(ENOMEM);
    }
    return 0;
}

int HlsAudioTranscoder::push(
    const AVPacket* packet,
    AVFormatContext* output_context,
    std::string& error
) {
    if (flushed_) {
        error = "Audio transcoder was already flushed";
        return AVERROR_EOF;
    }
    fallback_packet_pts_ = packet
        ? (packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts)
        : AV_NOPTS_VALUE;
    int result = avcodec_send_packet(decoder_, packet);
    if (result < 0) {
        setError(error, "Send audio packet to decoder failed", result);
        return result;
    }
    return receiveDecodedFrames(output_context, error);
}

int HlsAudioTranscoder::receiveDecodedFrames(
    AVFormatContext* output_context,
    std::string& error
) {
    AVFrame* frame = av_frame_alloc();
    if (!frame) {
        error = "Allocate decoded audio frame failed";
        return AVERROR(ENOMEM);
    }

    int result = 0;
    while (true) {
        result = avcodec_receive_frame(decoder_, frame);
        if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) {
            result = 0;
            break;
        }
        if (result < 0) {
            setError(error, "Receive decoded audio frame failed", result);
            break;
        }
        result = queueDecodedFrame(frame, output_context, error);
        av_frame_unref(frame);
        if (result < 0) {
            break;
        }
    }
    av_frame_free(&frame);
    return result;
}

int HlsAudioTranscoder::queueDecodedFrame(
    const AVFrame* frame,
    AVFormatContext* output_context,
    std::string& error
) {
    const int64_t delay = swr_get_delay(resampler_, decoder_->sample_rate);
    const int output_capacity = static_cast<int>(av_rescale_rnd(
        delay + frame->nb_samples,
        encoder_->sample_rate,
        decoder_->sample_rate,
        AV_ROUND_UP
    ));
    AVFrame* converted = allocateAudioFrame(encoder_, std::max(1, output_capacity), error);
    if (!converted) {
        return AVERROR(ENOMEM);
    }

    int result = swr_convert(
        resampler_,
        converted->extended_data,
        output_capacity,
        const_cast<const uint8_t**>(frame->extended_data),
        frame->nb_samples
    );
    if (result < 0) {
        setError(error, "Resample audio frame failed", result);
        av_frame_free(&converted);
        return result;
    }

    int64_t source_pts = frame->best_effort_timestamp;
    if (source_pts == AV_NOPTS_VALUE) {
        source_pts = frame->pts;
    }
    if (source_pts == AV_NOPTS_VALUE) {
        source_pts = fallback_packet_pts_;
    }
    if (source_pts != AV_NOPTS_VALUE) {
        source_pts = av_rescale_q(source_pts, input_stream_->time_base, encoder_->time_base);
    }

    result = queueConvertedSamples(converted, result, source_pts, error);
    av_frame_free(&converted);
    if (result < 0) {
        return result;
    }
    return encodeAvailable(output_context, false, error);
}

int HlsAudioTranscoder::queueConvertedSamples(
    AVFrame* converted,
    int sample_count,
    int64_t source_pts,
    std::string& error
) {
    if (sample_count <= 0) {
        return 0;
    }

    const int queued_samples = av_audio_fifo_size(fifo_);
    if (next_frame_pts_ == AV_NOPTS_VALUE) {
        next_frame_pts_ = source_pts == AV_NOPTS_VALUE ? 0 : source_pts;
    } else if (queued_samples == 0 && source_pts != AV_NOPTS_VALUE) {
        // packet 时间戳出现真实跳变时，从新的源时间重新开始；正常连续音频的时间戳与
        // next_frame_pts_ 相等，不做人工单调化，也不掩盖输入中的间隙。
        const int64_t difference = std::llabs(source_pts - next_frame_pts_);
        if (difference > std::max(1, encoder_->frame_size)) {
            next_frame_pts_ = source_pts;
        }
    }

    int result = av_audio_fifo_realloc(fifo_, queued_samples + sample_count);
    if (result < 0) {
        setError(error, "Grow audio FIFO failed", result);
        return result;
    }
    result = av_audio_fifo_write(
        fifo_,
        reinterpret_cast<void**>(converted->extended_data),
        sample_count
    );
    if (result < sample_count) {
        error = "Write resampled audio to FIFO failed";
        return result < 0 ? result : AVERROR(EIO);
    }
    return 0;
}

int HlsAudioTranscoder::encodeAvailable(
    AVFormatContext* output_context,
    bool flushing,
    std::string& error
) {
    const int frame_size = encoder_->frame_size > 0 ? encoder_->frame_size : 1024;
    while (av_audio_fifo_size(fifo_) >= frame_size || (flushing && av_audio_fifo_size(fifo_) > 0)) {
        const int available = av_audio_fifo_size(fifo_);
        const int samples_to_read = std::min(available, frame_size);
        const bool supports_small_last_frame =
            encoder_->codec && (encoder_->codec->capabilities & AV_CODEC_CAP_SMALL_LAST_FRAME);
        const int frame_samples =
            flushing && samples_to_read < frame_size && supports_small_last_frame
                ? samples_to_read
                : frame_size;

        AVFrame* frame = allocateAudioFrame(encoder_, frame_samples, error);
        if (!frame) {
            return AVERROR(ENOMEM);
        }
        int result = av_audio_fifo_read(
            fifo_,
            reinterpret_cast<void**>(frame->extended_data),
            samples_to_read
        );
        if (result < samples_to_read) {
            error = "Read resampled audio from FIFO failed";
            av_frame_free(&frame);
            return result < 0 ? result : AVERROR(EIO);
        }
        if (frame_samples > samples_to_read) {
            av_samples_set_silence(
                frame->extended_data,
                samples_to_read,
                frame_samples - samples_to_read,
                encoder_->ch_layout.nb_channels,
                encoder_->sample_fmt
            );
        }

        frame->pts = next_frame_pts_;
        next_frame_pts_ += frame_samples;
        result = sendEncoderFrame(frame, output_context, error);
        av_frame_free(&frame);
        if (result < 0) {
            return result;
        }
    }
    return 0;
}

int HlsAudioTranscoder::sendEncoderFrame(
    AVFrame* frame,
    AVFormatContext* output_context,
    std::string& error
) {
    int result = avcodec_send_frame(encoder_, frame);
    if (result < 0) {
        setError(error, "Send audio frame to AAC encoder failed", result);
        return result;
    }
    return receiveEncodedPackets(output_context, error);
}

int HlsAudioTranscoder::receiveEncodedPackets(
    AVFormatContext* output_context,
    std::string& error
) {
    AVPacket packet{};
    int result = 0;
    while (true) {
        result = avcodec_receive_packet(encoder_, &packet);
        if (result == AVERROR(EAGAIN) || result == AVERROR_EOF) {
            return 0;
        }
        if (result < 0) {
            setError(error, "Receive AAC packet failed", result);
            return result;
        }

        av_packet_rescale_ts(&packet, encoder_->time_base, output_stream_->time_base);
        packet.stream_index = output_stream_index_;
        packet.pos = -1;
        result = av_interleaved_write_frame(output_context, &packet);
        av_packet_unref(&packet);
        if (result < 0) {
            setError(error, "Write AAC packet to MPEG-TS failed", result);
            return result;
        }
    }
}

int HlsAudioTranscoder::flushResampler(
    AVFormatContext* output_context,
    std::string& error
) {
    while (true) {
        const int64_t delay = swr_get_delay(resampler_, decoder_->sample_rate);
        if (delay <= 0) {
            break;
        }
        const int output_capacity = static_cast<int>(av_rescale_rnd(
            delay,
            encoder_->sample_rate,
            decoder_->sample_rate,
            AV_ROUND_UP
        ));
        AVFrame* converted = allocateAudioFrame(encoder_, std::max(1, output_capacity), error);
        if (!converted) {
            return AVERROR(ENOMEM);
        }
        int result = swr_convert(
            resampler_,
            converted->extended_data,
            output_capacity,
            nullptr,
            0
        );
        if (result < 0) {
            setError(error, "Flush audio resampler failed", result);
            av_frame_free(&converted);
            return result;
        }
        if (result == 0) {
            av_frame_free(&converted);
            break;
        }
        result = queueConvertedSamples(converted, result, AV_NOPTS_VALUE, error);
        av_frame_free(&converted);
        if (result < 0) {
            return result;
        }
        result = encodeAvailable(output_context, false, error);
        if (result < 0) {
            return result;
        }
    }
    return 0;
}

int HlsAudioTranscoder::flush(
    AVFormatContext* output_context,
    std::string& error
) {
    if (flushed_) {
        return 0;
    }
    flushed_ = true;

    int result = avcodec_send_packet(decoder_, nullptr);
    if (result < 0 && result != AVERROR_EOF) {
        setError(error, "Flush audio decoder failed", result);
        return result;
    }
    result = receiveDecodedFrames(output_context, error);
    if (result < 0) {
        return result;
    }
    result = flushResampler(output_context, error);
    if (result < 0) {
        return result;
    }
    result = encodeAvailable(output_context, true, error);
    if (result < 0) {
        return result;
    }

    result = avcodec_send_frame(encoder_, nullptr);
    if (result < 0 && result != AVERROR_EOF) {
        setError(error, "Flush AAC encoder failed", result);
        return result;
    }
    return receiveEncodedPackets(output_context, error);
}

int HlsAudioTranscoder::sampleRate() const {
    return encoder_ ? encoder_->sample_rate : 0;
}

int HlsAudioTranscoder::channels() const {
    return encoder_ ? encoder_->ch_layout.nb_channels : 0;
}

int64_t HlsAudioTranscoder::bitRate() const {
    return encoder_ ? encoder_->bit_rate : 0;
}
