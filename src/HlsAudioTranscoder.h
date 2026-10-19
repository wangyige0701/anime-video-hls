#pragma once

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/audio_fifo.h>
#include <libswresample/swresample.h>
}

#include <memory>
#include <string>

// 单个 TS 分片内的音频转码器。
// 它与 demux/remux 循环运行在同一个 TsWorker 中，不创建线程；输入 packet 经过解码、
// 重采样和 AAC 编码后，由同一线程写入当前 MPEG-TS，避免跨线程共享 AVFormatContext。
class HlsAudioTranscoder {
public:
    static std::unique_ptr<HlsAudioTranscoder> create(
        AVStream* input_stream,
        AVStream* output_stream,
        int output_stream_index,
        std::string& error
    );

    ~HlsAudioTranscoder();

    HlsAudioTranscoder(const HlsAudioTranscoder&) = delete;
    HlsAudioTranscoder& operator=(const HlsAudioTranscoder&) = delete;

    int push(const AVPacket* packet, AVFormatContext* output_context, std::string& error);
    int flush(AVFormatContext* output_context, std::string& error);

    int sampleRate() const;
    int channels() const;
    int64_t bitRate() const;

private:
    HlsAudioTranscoder(AVStream* input_stream, AVStream* output_stream, int output_stream_index);

    int initialize(std::string& error);
    int receiveDecodedFrames(AVFormatContext* output_context, std::string& error);
    int queueDecodedFrame(const AVFrame* frame, AVFormatContext* output_context, std::string& error);
    int flushResampler(AVFormatContext* output_context, std::string& error);
    int queueConvertedSamples(AVFrame* converted, int sample_count, int64_t source_pts, std::string& error);
    int encodeAvailable(AVFormatContext* output_context, bool flushing, std::string& error);
    int sendEncoderFrame(AVFrame* frame, AVFormatContext* output_context, std::string& error);
    int receiveEncodedPackets(AVFormatContext* output_context, std::string& error);

    AVStream* input_stream_ = nullptr;
    AVStream* output_stream_ = nullptr;
    int output_stream_index_ = -1;
    AVCodecContext* decoder_ = nullptr;
    AVCodecContext* encoder_ = nullptr;
    SwrContext* resampler_ = nullptr;
    AVAudioFifo* fifo_ = nullptr;
    int64_t next_frame_pts_ = AV_NOPTS_VALUE;
    int64_t fallback_packet_pts_ = AV_NOPTS_VALUE;
    bool flushed_ = false;
};
