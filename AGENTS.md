# HLS 项目开发约定

## 项目实现原理

本项目是一个 Node.js 原生扩展，使用 FFmpeg 完成 HLS VOD 资源的读取和转封装：

- `Hls::Hls()` 打开输入媒体，选择主视频流，扫描字幕流，并预先计算所有视频分片的边界。
- 分片边界来自视频流的整数 PTS，且始终使用 `video_time_base` 解释；关键帧是可独立解码的分片起点。
- `Hls::generateSegment()` 每次从 context pool 获取一个独立的 `AVFormatContext`，seek 到目标 PTS 后读取 packet，将主视频和可被 MPEG-TS 支持的音频直接 remux 到内存 TS。
- remux 不解码、不重编码，也不主动重写原始 PTS/DTS，只在写入输出流前用 `av_packet_rescale_ts()` 转换时间基。
- H.264/H.265 在需要时经过 `h264_mp4toannexb` 或 `hevc_mp4toannexb` BSF，转换为 MPEG-TS 需要的 Annex B 码流；字幕则单独解码并生成 WebVTT 分片。
- media/subtitle m3u8 共享同一组分片序号和时间范围，TS 使用 `resend_headers` 确保每个分片包含 PAT/PMT 等必要信息，整体仍是连续的 VOD 时间轴。

## 时间轴与分片边界

### 核心不变量

1. **Segment 边界只由视频 KEY PTS 决定。** 音频、字幕或浮点秒数不能创建或移动视频 segment 边界。
2. **`start_pts/end_pts` 是唯一的 segment 时间轴。** 它们使用视频流 `time_base` 下的整数 PTS；`duration` 仅用于输出展示。
3. **`seek(BACKWARD)` 后必须丢弃 `start_pts` 之前的数据，并等待真正的起始 KEY。** 在视频起始关键帧确认前，任何音频 packet 也不得写入当前 segment。
4. **Remux 阶段不要人为修改正常 PTS/DTS，只做 `av_packet_rescale_ts()`。** B-frame 的 `PTS != DTS` 或 `pts < dts` 可能是正常编码结果。
5. **所有 TS 属于连续 VOD 时间轴，不使用 `initial_discontinuity` / `EXT-X-DISCONTINUITY`。**

### 只使用视频 PTS

`HlsSegment::start_pts` 和 `end_pts` 是媒体时间轴的唯一依据，类型为视频流 `time_base` 下的整数 PTS。`duration` 只用于 `EXTINF` 和字幕输出，不得反过来推导 PTS。

这样可以避免 `PTS -> double -> PTS` 的精度损失和额外转换。新增或修改分片计算逻辑时，不要用容器级 `duration` 反推最后一个 packet 的 PTS；最后一段应由最后一个视频 PTS 加边界余量确定。

预计算分片时应遵循：

1. 忽略没有 PTS 的视频 packet。
2. 只用视频关键帧创建分片边界。
3. 第一段从第一个有效视频关键帧开始。
4. 后续边界按 `(当前关键帧 PTS - 上一个分片 PTS) * av_q2d(video_time_base)` 判断是否达到目标时长。
5. 当前段的 `end_pts` 使用下一段的 `start_pts`；最后一段使用最后一个视频 PTS 加 1，避免最后一个 packet 被结束条件提前排除。

### seek 后必须重新对齐

`avformat_seek_file(..., AVSEEK_FLAG_BACKWARD)` 允许 FFmpeg 返回目标 PTS 之前的关键帧。例如目标是 10 秒时，demuxer 可能先返回 8 秒关键帧。`generateSegment()` 必须在 `video_started` 变为 true 之前丢弃所有 `pkt.pts < start_pts` 的 packet，并继续等待第一个 `pkt.pts >= start_pts` 的关键帧。

只有视频真正开始后才允许写入音频。否则音频可能从视频目标点之前进入分片，造成相邻分片重叠、画面跳回、重复或循环。

seek 成功后不要在 `generateSegment()` 中立即调用 `avformat_flush(input_ctx)`，避免人为干扰 seek 后的读取状态。`releaseCtx()` 归还 context pool 前的 flush 用于清理池中 context 的读状态，属于不同用途，应保留。

每个分片第一次真正写出的关键帧都应记录 `actualStartPts`、`targetStartPts` 和 `startDelta`。`startDelta` 接近 0 表示对齐正常；若出现明显负值，优先检查 seek 和 demuxer 索引，不要立即重新加入人工时间戳修正。

## PTS/DTS 与 remux 规则

- 保留输入 packet 的正常 PTS/DTS 关系，尤其不要把 `DTS` 缺失时无条件设为 `PTS`。
- 不要为了满足 `pts >= dts` 而强制修改时间戳；B-frame 的显示顺序和解码顺序不同，`PTS != DTS` 甚至 `pts < dts` 可能是正常编码结果。
- 不要使用 `last_dts` 或类似状态强制抬高 DTS，也不要用公式同时改写 PTS/DTS 来消除 `non monotonically increasing dts` 或 `pts < dts`。
- B-frame 中 `PTS != DTS` 是正常现象；转封装层的职责是保留编码器提供的时间戳，而不是模拟解码器重排。
- 写入输出流前只执行 `av_packet_rescale_ts(&pkt, in_stream->time_base, out_stream->time_base)`，并设置正确的输出 `stream_index` 与 `pkt.pos = -1`。
- `copyStreamProperties()` 已将输出流 `time_base` 设为输入流时间基；修改输出流属性时必须确认不会引入额外的时间基变换。

如果 FFmpeg 仍报告 DTS 或时间戳异常，应先记录原始 packet 的 PTS/DTS、流索引和 time_base，定位输入媒体或 demuxer 行为，再决定是否需要针对性处理。不得用全局修正掩盖正常的 B-frame 时间戳。

## MPEG-TS 与 BSF

- MPEG-TS 选项保持 `mpegts_flags=resend_headers`。当前所有分片属于同一条连续 VOD 时间轴，不要添加 `initial_discontinuity`，也不要在 m3u8 中人为添加 `#EXT-X-DISCONTINUITY`。
- H.264/H.265 的 Annex B BSF 必须保留；BSF 初始化时复制输入 `codecpar`，设置 `time_base_in`，然后调用 `av_bsf_init()`。
- 调用 `av_bsf_send_packet()` 后要检查返回值，再循环 `av_bsf_receive_packet()`；`EAGAIN` 和 `EOF` 表示当前没有更多输出，其他负值必须走明确的错误清理路径。
- 一个输入 packet 可能产生零个、一个或多个 BSF 输出 packet。不要在 send 后无条件 unref 再进入 receive 流程，也不要重复写入同一个 packet。
- 分片结束时可以向 BSF 发送 `nullptr` 做 drain，把过滤器缓存的尾部 packet 写入 muxer，并同样处理 receive 返回值。

## 字幕与 m3u8

字幕分片必须与视频分片共享同一条时间轴。由于 `HlsSegment` 不保存浮点 `start_time`，字幕边界应使用：

```cpp
const double video_tb = av_q2d(video_time_base);
double seg_start_time = seg.start_pts * video_tb;
double seg_end_time = seg.end_pts * video_tb;
```

`SubtitleSegment::start_time` 和 `duration` 只用于 WebVTT 内容和字幕 m3u8，不得成为视频分片边界的反向来源。media m3u8 保持 `EXT-X-TARGETDURATION`、`EXTINF`、VOD 和 `ENDLIST` 的现有生成方式，不因本次时间轴修复增加 discontinuity 标签。

## 架构文档同步要求

每次修改项目代码、构建配置或运行流程时，都必须同步检查并维护本 `AGENTS.md`。凡是影响项目架构、模块职责、调用关系、数据结构、关键处理流程、外部接口、构建方式、运行约束或验证方法的内容，都应在同一次修改中整理到本文档，确保后续开发可以直接查到当前实现方式和约束。

- 优先把新内容合并到已有的对应章节；只有现有结构无法清晰容纳时才新增章节，避免同一规则散落或重复描述。
- 文档描述的是当前有效架构，不是修改日志。实现被替换后，应同步修正或删除已经过时的说明，不要同时保留互相冲突的新旧方案。
- 记录可复用的设计结论和边界条件，并注明关键类、函数、字段或文件位置；不要只记录某次问题的临时现象或补丁过程。
- 修改完成前，应对照实际代码复核相关章节。纯实现细节未改变现有架构结论时可以不新增条目，但必须确认本文档原有描述仍然准确。

## 不要扩大修改范围

本类问题优先处理 `src/Hls.cpp` 和 `src/Hls.h` 的分片预计算、seek 后 packet 过滤、时间戳转封装、TS flags 和 BSF 流程。除非有独立证据，不要同时修改：

- `src/hls_napi.cpp`、`src/hls_napi.h`
- `src/hls_task_scheduler.cpp`、`src/hls_task_scheduler.h`
- `src/hls_ts_worker.h`
- context pool 的生命周期逻辑
- 字幕解析、WebVTT 生成、N-API Worker 或全局并发调度

保持修改范围集中，便于判断画面循环、严重错位和音画不同步问题究竟来自哪一层。

## 关键节点注释要求

关键节点必须添加**中文注释**，说明该处的业务目的、时间基单位和可能的边界条件。至少包括：

- 分片起点/终点计算，以及最后一段的结束 PTS 处理
- `AVSEEK_FLAG_BACKWARD` 后丢弃目标 PTS 之前 packet 的逻辑
- 第一个视频关键帧开启分片、视频开始前禁止写音频的逻辑
- PTS/DTS 只做 time_base 转换、不做人工修正的原因
- BSF send/receive/drain 的 packet 所有权和错误处理
- `resend_headers` 与连续 VOD 时间轴的关系
- 字幕从视频 `start_pts/end_pts` 换算时间的逻辑

注释应解释“为什么这样做”，不要只重复代码表面动作。新增日志中的 `actualStartPts`、`targetStartPts`、`startDelta` 等时间字段也要在附近说明单位和诊断目的。

## 验证要求

修改后至少执行：

1. `git diff --check`，确认没有空白和补丁格式问题。
2. 使用项目现有的 `npm run build:q` 或等价 CMake 构建，确认 C++ 源文件能够编译；若链接阶段因正在运行的 Node 进程占用 `hls.node` 失败，应记录为环境占用问题并在释放文件后重试。
3. 针对曾出现循环的视频请求连续的 `0.ts`、`1.ts`、`2.ts`、`3.ts`，检查 `actualStartPts`、`targetStartPts`、`startDelta` 是否接近预期。
4. 同时观察 FFmpeg 是否继续报告 `non monotonically increasing dts`、`pts < dts` 或 `Timestamps are unset`，并优先追查原始 PTS/DTS，而不是恢复全局人工修正。
