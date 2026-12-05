// hls_packet_timing.h

#pragma once

#include <cstdint>

// 分片内视频帧的归属判定结果。
// 抽成不依赖 FFmpeg 的纯函数，是为了让分片边界规则可以脱离解复用上下文做单元测试；
// Hls::generateSegment 只负责按结果丢弃 / 开段 / 写入。
enum class HlsVideoFrameAction {
    /** 缺少 PTS，无法放进时间轴，直接丢弃。 */
    DropMissingPts,
    /** PTS 已到达 end_pts，属于下一个分片，应结束当前分片。 */
    NextSegment,
    /** 尚未确认分片起点，且 PTS 早于 start_pts（seek 退到了上一个关键帧）。 */
    DropBeforeStart,
    /** 尚未确认分片起点，且不是关键帧；分片必须由关键帧开始。 */
    DropNonKey,
    /** 该帧就是分片起点（start_pts 之后的第一个关键帧）。 */
    StartSegment,
    /** 起点已确认，正常写入。 */
    Write,
};

// 与 AV_NOPTS_VALUE 相同的哨兵值。本模块刻意不引入 FFmpeg 头文件，
// 让单元测试可以只编译这一个 .cpp；Hls.cpp 里有 static_assert 保证两者一致。
inline constexpr int64_t kHlsNoPts = INT64_MIN;

/**
 * 判断一个视频 packet 在当前分片中的处理方式。
 *
 * 判定顺序与既有实现严格保持一致，唯一新增的是"起点确认之后仍然检查 PTS 下界"的语义说明：
 * open GOP 片源的关键帧（CRA）在解码顺序上先于它自己的前导帧（RASL），
 * 这些前导帧的 PTS 会小于 start_pts，但仍应写入当前分片——它们正好补上上一分片
 * 结尾与当前分片起点之间的显示空缺，且 dts 冲突已由 HlsDtsTracker 处理。
 *
 * @param pts 视频流 time_base 下的显示时间戳，可能缺失。
 * @param key 该 packet 是否带关键帧标记。
 * @param start_pts 分片起点（视频流 time_base，整数 PTS）。
 * @param end_pts 分片终点（下一个分片的 start_pts），本身不属于当前分片。
 * @param video_started 当前分片是否已经确认过起点关键帧。
 */
HlsVideoFrameAction hlsClassifyVideoFrame(
    int64_t pts,
    bool key,
    int64_t start_pts,
    int64_t end_pts,
    bool video_started
);

/**
 * 视频 dts 兜底状态机。
 *
 * MPEG-TS muxer 要求同一流 dts 严格递增，遇到回退直接返回 EINVAL 并拒包。
 * generateSegment 以前把这个错误连同 packet 一起丢掉，于是分片里少了一个参考帧，
 * 整个 GOP 解码成噪点（open GOP 片源尤其明显：2 分 33 秒起整段花屏就是这么来的）。
 *
 * 本结构只修复"缺失"和"回退"两种异常 dts，正常递增的时间戳原样返回，
 * 因此对 H.264 / HEVC / MPEG-2 等常见 remux 路径没有任何行为变化。
 */
struct HlsDtsTracker {
    /** 已经交给 muxer 的最后一个视频 dts；kHlsNoPts 表示本分片还没写过视频包。 */
    int64_t last_dts = kHlsNoPts;

    /** 一帧的时长（输出流 time_base），用于缺失 dts 的定位和回退时的最小步进。 */
    int64_t frame_step = 1;

    /**
     * 预计的最大重排量（输出流 time_base）。缺失 dts 的首帧按它提前，
     * 避免 muxer 自己按 pts 反推时把 dts 顶到后续真实 dts 之上——这正是原 bug 的直接原因。
     */
    int64_t reorder_margin = 0;

    /**
     * 返回可以安全写进 muxer 的 dts。
     *
     * @param pts 输出流 time_base 下的显示时间戳，调用方保证不是 kHlsNoPts。
     * @param dts 输出流 time_base 下的解码时间戳，可能缺失或回退。
     * @param repaired 非空时写回是否发生了修正，用于日志统计。
     * @param skip 非空时写回是否必须丢弃该 packet；只有"PTS 已经落在已写时间轴之内、
     *             又无法在不破坏单调性的前提下给出合法 dts"时才会置位。
     * @return 应写进 muxer 的 dts；对同一流保证严格递增。
     */
    int64_t resolve(int64_t pts, int64_t dts, bool* repaired, bool* skip);
};
