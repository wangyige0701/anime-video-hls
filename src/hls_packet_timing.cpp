// hls_packet_timing.cpp

#include <hls_packet_timing.h>

#include <algorithm>

HlsVideoFrameAction hlsClassifyVideoFrame(
    int64_t pts,
    bool key,
    int64_t start_pts,
    int64_t end_pts,
    bool video_started
) {
    if (pts == kHlsNoPts) {
        return HlsVideoFrameAction::DropMissingPts;
    }

    // end_pts 属于下一个分片：第一个 PTS >= end_pts 的视频包通常就是下一段的关键帧。
    if (pts >= end_pts) {
        return HlsVideoFrameAction::NextSegment;
    }

    if (!video_started) {
        // AVSEEK_FLAG_BACKWARD 允许停在目标之前的关键帧，这些包都不属于当前分片。
        if (pts < start_pts) {
            return HlsVideoFrameAction::DropBeforeStart;
        }

        // 分片必须从关键帧开始，否则播放器无法独立解码该段。
        if (!key) {
            return HlsVideoFrameAction::DropNonKey;
        }

        return HlsVideoFrameAction::StartSegment;
    }

    return HlsVideoFrameAction::Write;
}

int64_t HlsDtsTracker::resolve(int64_t pts, int64_t dts, bool* repaired, bool* skip) {
    if (repaired) {
        *repaired = false;
    }
    if (skip) {
        *skip = false;
    }

    // 调用方已丢弃没有 PTS 的 packet，这里不做任何推断，也不更新状态。
    if (pts == kHlsNoPts) {
        return dts;
    }

    const int64_t step = std::max<int64_t>(1, frame_step);
    int64_t resolved = dts;
    bool fixed = false;

    if (resolved == kHlsNoPts) {
        if (last_dts == kHlsNoPts) {
            // 分片首帧且容器给不出 dts（mkv 不存 DTS，seek 之后没有前序 packet 可供重建）。
            // 按构造阶段统计到的重排量保守提前，保证它落在所有后续真实 dts 之前。
            resolved = pts - std::max<int64_t>(reorder_margin, step);
            if (resolved < 0) {
                // 首段起点常见 pts=0：负 dts 会让 muxer 给整段加偏移，贴到 0 更稳。
                resolved = 0;
            }
        } else {
            // 后续缺失 dts 的包：只前进 1 个 tick，尽量给真实 dts 留出空档，
            // 避免"自己抬高 dts 把后面的真实 dts 判成回退"。
            resolved = last_dts + 1;
        }
        fixed = true;
    } else if (last_dts != kHlsNoPts && resolved <= last_dts) {
        // 真实 dts 回退：只在 open GOP 分片起点这类极端输入上出现。
        // 宁可让该帧 dts 前进 1 个 tick，也绝不丢帧——丢掉一帧参考帧会让整个 GOP 无法解码。
        resolved = last_dts + 1;
        fixed = true;
    }

    // mpegts 还会拒绝 dts > pts（"pts < dts"），所以必须在保持单调的前提下压回 PTS。
    if (resolved > pts) {
        if (last_dts == kHlsNoPts || pts > last_dts) {
            resolved = pts;
            fixed = true;
        } else {
            // PTS 已经落在已写时间轴之内，又找不到既不回退也不超过 PTS 的 dts：
            // 这一帧无论如何都无法被正确解码，丢弃它并让调用方记日志，不拖垮整个分片。
            if (skip) {
                *skip = true;
            }
            if (repaired) {
                *repaired = true;
            }
            return resolved;
        }
    }

    if (last_dts == kHlsNoPts || resolved > last_dts) {
        last_dts = resolved;
    }

    if (repaired) {
        *repaired = fixed;
    }
    return resolved;
}
