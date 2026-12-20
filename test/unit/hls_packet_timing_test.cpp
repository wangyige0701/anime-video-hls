// hls_packet_timing_test.cpp
//
// 覆盖分片边界判定与视频 dts 兜底策略。
// 用例里的时间戳取自一次实际故障的包序列（open GOP、关键帧间隔 10.427s、
// mkv time_base=1/1000），用表驱动方式重放，不依赖任何完整视频文件。

#include <hls_packet_timing.h>

#include <gtest/gtest.h>

extern "C" {
#include <libavutil/avutil.h>
}

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace {

// 一帧时长 41ms（23.976fps 在 1/1000 时间基下的取值），重排余量 3 帧。
constexpr int64_t kFrameStep = 41;
constexpr int64_t kReorderMargin = 3 * kFrameStep;

HlsDtsTracker makeTracker() {
    HlsDtsTracker tracker;
    tracker.frame_step = kFrameStep;
    tracker.reorder_margin = kReorderMargin;
    return tracker;
}

// 一次解析的完整结果，便于断言"修没修、丢没丢"。
struct Outcome {
    int64_t dts = kHlsNoPts;
    bool repaired = false;
    bool skip = false;
};

Outcome resolve(HlsDtsTracker& tracker, int64_t pts, int64_t dts) {
    Outcome outcome;
    outcome.dts = tracker.resolve(pts, dts, &outcome.repaired, &outcome.skip);
    return outcome;
}

struct TimingSample {
    int64_t pts;
    int64_t dts;
    const char* note;
};

}  // namespace

// 哨兵值必须与 FFmpeg 完全一致，否则 Hls.cpp 里的判断会失效。
TEST(HlsPacketTimingSentinel, MatchesFfmpegNoPts) {
    EXPECT_EQ(kHlsNoPts, AV_NOPTS_VALUE);
}

TEST(HlsClassifyVideoFrame, MissingPtsIsDropped) {
    EXPECT_EQ(
        hlsClassifyVideoFrame(kHlsNoPts, true, 143644, 154071, false),
        HlsVideoFrameAction::DropMissingPts
    );
    EXPECT_EQ(
        hlsClassifyVideoFrame(kHlsNoPts, true, 143644, 154071, true),
        HlsVideoFrameAction::DropMissingPts
    );
}

TEST(HlsClassifyVideoFrame, EndPtsStartsNextSegment) {
    EXPECT_EQ(
        hlsClassifyVideoFrame(154071, true, 143644, 154071, true),
        HlsVideoFrameAction::NextSegment
    );
    EXPECT_EQ(
        hlsClassifyVideoFrame(164498, true, 154071, 164498, false),
        HlsVideoFrameAction::NextSegment
    );
}

TEST(HlsClassifyVideoFrame, BeforeStartIsDropped) {
    // seek 会退到上一个关键帧，这些帧不属于当前分片。
    EXPECT_EQ(
        hlsClassifyVideoFrame(143644, true, 154071, 164498, false),
        HlsVideoFrameAction::DropBeforeStart
    );
    EXPECT_EQ(
        hlsClassifyVideoFrame(154000, false, 154071, 164498, false),
        HlsVideoFrameAction::DropBeforeStart
    );
}

TEST(HlsClassifyVideoFrame, NonKeyBeforeStartIsDropped) {
    EXPECT_EQ(
        hlsClassifyVideoFrame(154154, false, 154071, 164498, false),
        HlsVideoFrameAction::DropNonKey
    );
}

TEST(HlsClassifyVideoFrame, KeyAtStartStartsSegment) {
    EXPECT_EQ(
        hlsClassifyVideoFrame(154071, true, 154071, 164498, false),
        HlsVideoFrameAction::StartSegment
    );
}

TEST(HlsClassifyVideoFrame, StartedSegmentWritesEveryFrame) {
    EXPECT_EQ(
        hlsClassifyVideoFrame(154196, false, 154071, 164498, true),
        HlsVideoFrameAction::Write
    );
    // open GOP 的前导帧 PTS 早于 start_pts，但它在解码顺序上晚于关键帧，
    // 正好补上上一分片结尾的显示空缺，所以仍然写入当前分片。
    EXPECT_EQ(
        hlsClassifyVideoFrame(153987, false, 154071, 164498, true),
        HlsVideoFrameAction::Write
    );
}

TEST(HlsBackfillLeadingDts, EmptyCountReturnsEmpty) {
    EXPECT_TRUE(hlsBackfillLeadingDts(495450, 0, 3690).empty());
}

TEST(HlsBackfillLeadingDts, WalksBackFromAnchorByFrameStep) {
    // 实际分片 1 的首部：锚点 dts=495450，前两包缺 dts，帧步进 41ms(3690 tick)。
    const std::vector<int64_t> values = hlsBackfillLeadingDts(495450, 2, 3690);
    ASSERT_EQ(values.size(), 2u);
    EXPECT_EQ(values[0], 488070);
    EXPECT_EQ(values[1], 491760);
    EXPECT_LT(values[0], values[1]);
    EXPECT_LT(values[1], 495450);
}

TEST(HlsBackfillLeadingDts, SingleLeadingPacket) {
    const std::vector<int64_t> values = hlsBackfillLeadingDts(1000, 1, 100);
    ASSERT_EQ(values.size(), 1u);
    EXPECT_EQ(values[0], 900);
}

TEST(HlsBackfillLeadingDts, OpenGopLeadingSampleMatchesFullFileDts) {
    // open GOP 夹具 seek 后首部：key PTS=2002、RASL 1960、RASL 1919(锚点 dts=1919)。
    // 整片解复用时三帧 dts 依次为 1835、1877、1919，跨度为 42ms。
    const std::vector<int64_t> values = hlsBackfillLeadingDts(1919, 2, 42);
    ASSERT_EQ(values.size(), 2u);
    EXPECT_EQ(values[0], 1835);
    EXPECT_EQ(values[1], 1877);
}

TEST(HlsBackfillLeadingDts, ZeroOrNegativeStepUsesOneTick) {
    EXPECT_EQ(
        hlsBackfillLeadingDts(1000, 2, 0),
        (std::vector<int64_t>{998, 999})
    );
    EXPECT_EQ(
        hlsBackfillLeadingDts(1000, 2, -50),
        (std::vector<int64_t>{998, 999})
    );
}

TEST(HlsBackfillLeadingDts, DistributesInsideAvailableWindowWhenFullStepDoesNotFit) {
    // 锚点前放不下 count*step：在 [0, anchor) 内均匀分布，不能产生负 dts。
    const std::vector<int64_t> values = hlsBackfillLeadingDts(4000, 3, 2000);
    ASSERT_EQ(values.size(), 3u);
    EXPECT_EQ(values[0], 0);
    EXPECT_EQ(values[1], 1333);
    EXPECT_EQ(values[2], 2666);
    EXPECT_LT(values[2], 4000);
    for (size_t i = 1; i < values.size(); ++i) {
        EXPECT_GT(values[i], values[i - 1]);
    }
}

TEST(HlsBackfillLeadingDts, NearZeroAnchorFallsBackToTickSequence) {
    EXPECT_EQ(
        hlsBackfillLeadingDts(0, 2, 3690),
        (std::vector<int64_t>{0, 1})
    );
    EXPECT_EQ(
        hlsBackfillLeadingDts(1, 3, 3690),
        (std::vector<int64_t>{0, 1, 2})
    );
    // 空间足够铺开时仍均匀分布而不是直接退化为连续 tick。
    EXPECT_EQ(
        hlsBackfillLeadingDts(4, 2, 3690),
        (std::vector<int64_t>{0, 2})
    );
}

TEST(HlsBackfillLeadingDts, ExtremeValuesDoNotOverflow) {
    const int64_t max = std::numeric_limits<int64_t>::max();
    const std::vector<int64_t> byStep = hlsBackfillLeadingDts(max, 2, 1);
    ASSERT_EQ(byStep.size(), 2u);
    EXPECT_EQ(byStep[0], max - 2);
    EXPECT_EQ(byStep[1], max - 1);

    // 完整步进放不下时走均匀分布分支，乘法同样不能溢出。
    const std::vector<int64_t> distributed = hlsBackfillLeadingDts(max, 2, max);
    ASSERT_EQ(distributed.size(), 2u);
    EXPECT_EQ(distributed[0], 0);
    EXPECT_GT(distributed[1], distributed[0]);
    EXPECT_LT(distributed[1], max);
}

TEST(HlsBackfillLeadingDts, ZeroAnchorPreservesClampFallbackSequence) {
    // 首段 PTS 从 0 开始时无法容纳负 dts：回填得到 0、1 tick，锚点由 tracker 顺延到 2 tick，
    // 与修复前首段字节级输出保持一致。
    HlsDtsTracker tracker = makeTracker();
    const std::vector<int64_t> head = hlsBackfillLeadingDts(0, 2, 3690);
    ASSERT_EQ(head.size(), 2u);
    EXPECT_EQ(head, (std::vector<int64_t>{0, 1}));

    const Outcome first = resolve(tracker, 0, head[0]);
    const Outcome second = resolve(tracker, 33750, head[1]);
    const Outcome anchor = resolve(tracker, 18810, 0);
    EXPECT_EQ(first.dts, 0);
    EXPECT_EQ(second.dts, 1);
    EXPECT_FALSE(first.repaired);
    EXPECT_FALSE(second.repaired);
    EXPECT_EQ(anchor.dts, 2);
    EXPECT_TRUE(anchor.repaired);
    EXPECT_FALSE(anchor.skip);
}

TEST(HlsBackfillLeadingDts, BackfilledSequenceThenAnchorAndBodyStayMonotonic) {
    HlsDtsTracker tracker = makeTracker();
    const std::vector<int64_t> head = hlsBackfillLeadingDts(495450, 2, 3690);
    ASSERT_EQ(head.size(), 2u);

    struct Sample {
        int64_t pts;
        int64_t dts;
        const char* note;
    };
    const std::vector<Sample> samples = {
        {495450, head[0], "keyframe"},
        {510480, head[1], "second leading packet"},
        {503010, 495450, "anchor"},
        {499230, 499230, "body"},
        {506790, 503010, "body"},
        {525510, 506790, "body"},
    };

    int64_t previous = kHlsNoPts;
    for (const Sample& sample : samples) {
        const Outcome outcome = resolve(tracker, sample.pts, sample.dts);
        EXPECT_FALSE(outcome.repaired) << sample.note;
        EXPECT_FALSE(outcome.skip) << sample.note;
        EXPECT_EQ(outcome.dts, sample.dts) << sample.note;
        EXPECT_GT(outcome.dts, previous) << sample.note;
        EXPECT_LE(outcome.dts, sample.pts) << sample.note;
        previous = outcome.dts;
    }
}

TEST(HlsBackfillLeadingDts, OpenGopLeadingPicturesStayDecodable) {
    HlsDtsTracker tracker = makeTracker();
    const std::vector<int64_t> head = hlsBackfillLeadingDts(1919, 2, 41);
    ASSERT_EQ(head.size(), 2u);

    struct Sample {
        int64_t pts;
        int64_t dts;
        const char* note;
    };
    // open GOP：关键帧 PTS 2002，随后两帧 RASL 的 PTS 反而更小，但解码 dts 仍严格递增。
    const std::vector<Sample> samples = {
        {2002, head[0], "CRA"},
        {1960, head[1], "RASL 1"},
        {1919, 1919, "RASL 2"},
        {2211, 1960, "next reference"},
        {2127, 2002, "B frame"},
        {2044, 2044, "B frame"},
    };

    int64_t previous = kHlsNoPts;
    for (const Sample& sample : samples) {
        const Outcome outcome = resolve(tracker, sample.pts, sample.dts);
        EXPECT_FALSE(outcome.skip) << sample.note;
        EXPECT_GT(outcome.dts, previous) << sample.note;
        EXPECT_LE(outcome.dts, sample.pts) << sample.note;
        previous = outcome.dts;
    }
    EXPECT_EQ(tracker.last_dts, 2044);
}

TEST(HlsDtsTracker, NormalSeqIsNotTouched) {
    HlsDtsTracker tracker = makeTracker();
    // 常规 closed GOP 的解码顺序：dts 严格递增，这里是原样透传的基线。
    const std::vector<TimingSample> samples = {
        {143518, 143518, "closed GOP 首帧"},
        {143602, 143560, "B 帧 pts/dts 不同"},
        {143810, 143602, "B 帧 pts/dts 不同"},
        {143727, 143644, "B 帧 pts/dts 不同"},
        {143685, 143685, "正常递增"},
    };

    for (const auto& sample : samples) {
        const Outcome outcome = resolve(tracker, sample.pts, sample.dts);
        EXPECT_EQ(outcome.dts, sample.dts) << sample.note;
        EXPECT_FALSE(outcome.repaired) << sample.note;
        EXPECT_FALSE(outcome.skip) << sample.note;
    }
    EXPECT_EQ(tracker.last_dts, 143685);
}

TEST(HlsDtsTracker, MissingDtsUsesReorderMargin) {
    HlsDtsTracker tracker = makeTracker();

    // seek 落在关键帧上时 demuxer 给不出 dts，必须自己给一个保守值。
    const Outcome outcome = resolve(tracker, 154071, kHlsNoPts);

    EXPECT_TRUE(outcome.repaired);
    EXPECT_FALSE(outcome.skip);
    EXPECT_EQ(outcome.dts, 154071 - kReorderMargin);
    EXPECT_LT(outcome.dts, 154071);
    EXPECT_EQ(tracker.last_dts, outcome.dts);
}

TEST(HlsDtsTracker, MissingDtsCrawlsOneTickAfterFirst) {
    HlsDtsTracker tracker = makeTracker();
    resolve(tracker, 154071, kHlsNoPts);
    const int64_t first = tracker.last_dts;

    // 第二个缺失 dts 的包只前进 1 个 tick：给后续真实 dts 留最大空档。
    const Outcome outcome = resolve(tracker, 154029, kHlsNoPts);
    EXPECT_TRUE(outcome.repaired);
    EXPECT_EQ(outcome.dts, first + 1);
    EXPECT_LE(outcome.dts, 154029);
}

TEST(HlsDtsTracker, FirstSegmentStartClampsToZero) {
    HlsDtsTracker tracker = makeTracker();

    // 首段 pts=0：负 dts 会让 muxer 给整段加偏移，因此贴到 0。
    const Outcome outcome = resolve(tracker, 0, kHlsNoPts);
    EXPECT_TRUE(outcome.repaired);
    EXPECT_EQ(outcome.dts, 0);
}

TEST(HlsDtsTracker, RealDeltaRetreatIsKeptInsteadOfDropped) {
    HlsDtsTracker tracker = makeTracker();
    resolve(tracker, 154071, kHlsNoPts);
    resolve(tracker, 154029, kHlsNoPts);
    const int64_t before = tracker.last_dts;

    // 真实 dts 回退：抬到 last + 1，绝不丢帧。
    const Outcome outcome = resolve(tracker, 153987, 153907);
    EXPECT_TRUE(outcome.repaired);
    EXPECT_FALSE(outcome.skip);
    EXPECT_EQ(outcome.dts, before + 1);
    EXPECT_EQ(tracker.last_dts, outcome.dts);
}

TEST(HlsDtsTracker, RealSegmentHeadSequenceStaysMonotonic) {
    // 故障分片起点的解码顺序前 8 个包：
    // 前两个 dts 缺失，第三个恢复为真实 dts，落在已推进的 dts 之后。
    HlsDtsTracker tracker = makeTracker();
    const std::vector<TimingSample> samples = {
        {154071, kHlsNoPts, "CRA 关键帧，dts 缺失"},
        {154029, kHlsNoPts, "RASL 前导帧，dts 缺失"},
        {153987, 153987, "RASL 前导帧，真实 dts"},
        {154196, 154029, "TRAIL 参考帧"},
        {154154, 154071, "TRAIL"},
        {154112, 154112, "TRAIL"},
        {154321, 154154, "TRAIL"},
        {154279, 154196, "TRAIL"},
    };

    int64_t previous = kHlsNoPts;
    int repaired_count = 0;
    for (const auto& sample : samples) {
        const Outcome outcome = resolve(tracker, sample.pts, sample.dts);
        ASSERT_FALSE(outcome.skip) << sample.note;
        if (outcome.repaired) {
            ++repaired_count;
        }
        // 每个包都必须严格递增，否则 mpegts muxer 会直接拒包。
        ASSERT_GT(outcome.dts, previous) << sample.note;
        // mpegts 还会拒绝 dts > pts，参考帧不允许因为时间戳被丢弃。
        ASSERT_LE(outcome.dts, sample.pts) << sample.note;
        previous = outcome.dts;
    }

    EXPECT_GT(repaired_count, 0);
    EXPECT_EQ(tracker.last_dts, previous);
}

TEST(HlsDtsTracker, ReplayKeepsEveryFrameWhenDtsMissingEverywhere) {
    // 极端输入：所有 packet 都没有 dts（部分裸流）。策略必须保证不丢帧且单调递增。
    HlsDtsTracker tracker = makeTracker();
    const std::vector<int64_t> pts_list = {0, 167, 83, 125, 42, 250, 208};

    int64_t previous = kHlsNoPts;
    for (const int64_t pts : pts_list) {
        const Outcome outcome = resolve(tracker, pts, kHlsNoPts);
        EXPECT_TRUE(outcome.repaired);
        EXPECT_FALSE(outcome.skip);
        ASSERT_GT(outcome.dts, previous);
        previous = outcome.dts;
    }
}

TEST(HlsDtsTracker, DtsAbovePtsIsPulledBack) {
    HlsDtsTracker tracker = makeTracker();

    // 容器偶尔给出 dts > pts 的异常包；只要压回 pts 仍保持单调，就压回去。
    const Outcome outcome = resolve(tracker, 1000, 1200);
    EXPECT_TRUE(outcome.repaired);
    EXPECT_EQ(outcome.dts, 1000);
}

TEST(HlsDtsTracker, SkipWhenPtsIsAlreadyBehindTimeline) {
    HlsDtsTracker tracker = makeTracker();
    resolve(tracker, 1000, 1000);

    // pts 已经在已写时间轴之内，又没有既不回退也不超过 pts 的 dts：
    // 这一帧无法被正确解码，必须跳过，而不是让 muxer 拒包拖垮整段。
    const Outcome outcome = resolve(tracker, 990, 995);
    EXPECT_TRUE(outcome.skip);
    EXPECT_EQ(tracker.last_dts, 1000);
}
