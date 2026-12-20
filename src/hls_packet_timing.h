// hls_packet_timing.h

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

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
 * 判定顺序就是分片归属规则：先看有没有 PTS，再看是否越过 end_pts，最后在起点确认前
 * 依次丢弃起点之前的包和非关键帧；起点之后遇到的第一个关键帧才是 StartSegment。
 *
 * 起点确认之后不再检查 PTS 下界：open GOP 片源的关键帧（CRA）在解码顺序上先于它自己的
 * 前导帧（RASL），这些前导帧的 PTS 小于 start_pts，但仍应写入当前分片——它们补上上一
 * 分片结尾与当前分片起点之间的显示空缺，dts 冲突已由 HlsDtsTracker 处理。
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
 * 为分片首部连续缺失 dts 的视频包回填 dts。
 *
 * 调用方在 `seek` 后先暂存缺少 dts 的视频包，直到遇到第一个带有效 dts 的包（锚点），
 * 再用锚点的输出流 time_base dts 和帧步进算出这些前导包的 dts。这样首包不会被人为
 * 推到很早的位置，分片之间的解码时间线才能与上一段连续衔接；否则 hls.js 会判定分片
 * 时间轴重叠并平移样本，Chrome MSE 会出现丢帧和随机访问点告警。
 *
 * @param first_known_dts 锚点包的 dts（输出流 time_base）。
 * @param count 锚点之前连续缺失 dts 的视频包数量；返回数组长度与之一致。
 * @param frame_step 相邻帧的 dts 步进（输出流 time_base），非法值按至少 1 tick 处理。
 * @return 按解码顺序排列的前导包 dts。
 *
 * 规则：
 * - 锚点之前能容纳完整步进时，按 `anchor - (count - i) * step` 向前等距回推，最后一个
 *   回填值严格小于锚点。
 * - 回推会落到负数时，不为负值（mpegts muxer 会给整段加偏移，破坏跨分片时间轴），
 *   改为在 `[0, first_known_dts)` 内把 count 个时间戳均匀分布；空间不足一个 tick 时
 *   退回 `0, 1, 2, ...` 连续 tick，由 HlsDtsTracker 把锚点及后续包顺延到合法位置。
 * - 本函数不修改 HlsDtsTracker 状态，调用方需按返回顺序依次送入 resolve，再处理锚点包。
 */
std::vector<int64_t> hlsBackfillLeadingDts(
    int64_t first_known_dts,
    std::size_t count,
    int64_t frame_step
);

/**
 * 视频 dts 兜底状态机。
 *
 * MPEG-TS muxer 要求同一流 dts 严格递增，回退或重复会直接返回 EINVAL 并拒收该 packet。
 * 被拒收的 packet 不会向上报告错误，只是从输出里消失；如果它是后续帧的参考帧，
 * 该分片内整个 GOP 都无法正确解码，表现为一段画面异常，直到下一个随机访问点才恢复。
 *
 * 分片首部连续缺失 dts 的包会先由 hlsBackfillLeadingDts 在知道锚点 dts 后回填；
 * 本结构仍负责"缺失"和"回退"两种异常 dts，正常递增的时间戳原样返回。直接以缺失 dts
 * 调用本结构只作为找不到任何锚点（例如整段都没有 dts 或达到暂存上限）时的降级路径。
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
