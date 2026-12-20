# HLS 项目开发约定

## 项目实现原理

本项目是一个 Node.js 原生扩展，使用 FFmpeg 完成 HLS VOD 资源的读取和转封装：

- `Hls::Hls()` 打开输入媒体，选择主视频流，扫描字幕流，并预先计算所有视频分片的边界。
- 分片边界来自视频流的整数 PTS，且始终使用 `video_time_base` 解释；关键帧是可独立解码的分片起点。
- `Hls::generateSegment()` 每次从 context pool 获取一个独立的 `AVFormatContext`，seek 到目标 PTS 后读取 packet，将主视频和音频写入内存 TS；主视频与音频白名单直接 remux，其他音频在当前 TS Worker 内实时转为 AAC。
- 主视频和白名单音频的 remux 不解码、不重编码，也不主动重写原始 PTS/DTS，只在写入输出流前用 `av_packet_rescale_ts()` 转换时间基。
- 写 muxer 前，主视频的 dts 会经过 `src/hls_packet_timing.cpp` 的 `HlsDtsTracker` 做最小修正：只补齐"缺失 dts"和修正"相对已写值回退"的包，正常递增的时间戳原样透传。mpegts 要求同一流 dts 严格递增，回退会被直接拒包。seek 后最先返回的首部视频包缺失 dts 时，`generateSegment()` 会有限暂存这些包，等第一个有效 dts 锚点出现后由 `hlsBackfillLeadingDts` 按帧步进向前回填；没有锚点（整段缺 dts 或达到暂存上限）才退回 tracker 自身的估算兜底。
- `HlsAudioTranscoder` 为每条非白名单音轨维护 decoder、libswresample、`AVAudioFifo` 与 AAC-LC encoder；它由当前 TS Worker 顺序驱动并写入同一个 muxer，不创建额外音频线程。
- H.264/H.265 在需要时经过 `h264_mp4toannexb` 或 `hevc_mp4toannexb` BSF，转换为 MPEG-TS 需要的 Annex B 码流；字幕则单独解码并生成 WebVTT 分片。
- media/subtitle m3u8 共享同一组分片序号和时间范围，TS 使用 `resend_headers` 确保每个分片包含 PAT/PMT 等必要信息，整体仍是连续的 VOD 时间轴。
- `HlsImageTrack` 使用同一组 `HlsSegment` 生成 hls.js 1.7 图片 I-frame 轨道；图片在请求时才解码、缩放和编码，不参与 TS remux，也不改变视频或字幕时间轴。
- Node 首次调用 `image(index)` 时，`HlsImageTaskPool` 才创建独立 `std::thread`；图片任务不占用现有 libuv TS Worker，并由 `imageMaxConcurrency` 限制单实例最大线程数。

## 时间轴与分片边界

### 核心不变量

1. **Segment 边界只由视频 KEY PTS 决定。** 音频、字幕或浮点秒数不能创建或移动视频 segment 边界。
2. **`start_pts/end_pts` 是唯一的 segment 时间轴。** 它们使用视频流 `time_base` 下的整数 PTS；`duration` 仅用于输出展示。
3. **`seek(BACKWARD)` 后必须丢弃 `start_pts` 之前的数据，并等待真正的起始 KEY。** 在视频起始关键帧确认前，位于起点后的音频可以有限暂存，但不得写入当前 segment。
4. **Remux 阶段不要人为修改正常 PTS/DTS，只做 `av_packet_rescale_ts()`。** B-frame 的 `PTS != DTS` 或 `pts < dts` 可能是正常编码结果。
5. **所有 TS 属于连续 VOD 时间轴，不使用 `initial_discontinuity` / `EXT-X-DISCONTINUITY`。**
6. **每个现有视频 segment 最多对应一张预览图。** 图片使用该段 `start_pts` 的关键帧；`end_pts` 是下一段的 `start_pts` 且不属于当前段，禁止把结束关键帧重复写进当前图片分片。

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

只有视频真正开始后才允许写入音频。否则音频可能从视频目标点之前进入分片，造成相邻分片重叠、画面跳回、重复或循环。容器交织顺序可能先返回 `start_pts` 之后的音频、再返回起始视频关键帧；这些音频按 demux 顺序暂存，确认关键帧后再回放。暂存只接收时间戳不早于当前分片起点的音频，并同时限制 packet 数和总字节数；无时间戳或超出限制时不得无界占用内存。

seek 成功后不要在 `generateSegment()` 中立即调用 `avformat_flush(input_ctx)`，避免人为干扰 seek 后的读取状态。`releaseCtx()` 归还 context pool 前的 flush 用于清理池中 context 的读状态，属于不同用途，应保留。

每个分片第一次真正写出的关键帧都应记录 `actualStartPts`、`targetStartPts` 和 `startDelta`。`startDelta` 接近 0 表示对齐正常；若出现明显负值，优先检查 seek 和 demuxer 索引，不要立即重新加入人工时间戳修正。

## 音频 remux 与实时转码

- 直接 remux 白名单为 AAC、MP2、MP3、AC3、EAC3、DTS 和 TrueHD；该列表只表示允许原编码进入 MPEG-TS，不参与分片边界计算。
- 白名单外的音频不能静默丢弃，由 `HlsAudioTranscoder` 解码、重采样后编码为 AAC-LC。尽量保留源采样率和声道布局；编码器不支持时回退到可用采样率与相同声道数或双声道布局。
- 单声道 AAC 默认 128kbps、双声道 192kbps，多声道按每声道 64kbps 计算且最高 512kbps。编码输出流继承输入流 metadata 与 disposition。
- 每条待转码音轨拥有独立 decoder、resampler、FIFO 和 encoder，但都在调用 `Hls::generateSegment()` 的同一个 TS Worker 内顺序执行。禁止另开音频线程或并发调用同一个输入 `AVFormatContext` 或输出 muxer。
- 输入 packet 保持所属音频流时间基进入 decoder；解码帧时间戳转换到 AAC encoder 时间基，编码 packet 再转换到输出流时间基。不得拿视频 time base 直接解释音频时间戳，也不得用音频时间戳移动视频分片边界。
- 分片结束时按 decoder、resampler、FIFO、encoder 的顺序排空，最后不足一个 AAC frame 的样本按编码器能力输出或补静音。AAC 固有的编码预滚可以使首个编码 packet 的时间戳略早于视频关键帧，这不等同于把 `start_pts` 之前的源音频写入分片。
- 初始化或处理任一阶段失败时，当前 TS 分片生成必须明确失败并记录对应输入流及 FFmpeg 错误，不能退化成无声音频。`CMakeLists.txt` 必须链接 `swresample`。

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

`SubtitleSegment::start_time` 和 `duration` 只用于 WebVTT 内容和字幕 m3u8，不得成为视频分片边界的反向来源。media m3u8 保持 `EXT-X-TARGETDURATION`、`EXTINF`、VOD 和 `ENDLIST` 的现有生成方式，不因时间轴实现增加 discontinuity 标签。

## JPEG I-frame 图片轨道

### 协议与接口

hls.js 1.7 使用 JPEG I-frame variant，而不是 `EXT-X-IMAGE-STREAM-INF` 或雪碧图协议：

- `Hls::master()` 通过 `#EXT-X-I-FRAME-STREAM-INF` 声明图片轨道，`CODECS` 必须是 `mjpg`。
- `HlsImageTrack::playlist()` 输出 `#EXT-X-I-FRAMES-ONLY` VOD playlist，并通过 `EXT-X-MAP` 引用独立 fMP4 初始化段。
- 每个 `.m4s` 只能包含一个 JPEG sample，结构为 `moof + mdat`；hls.js 会直接把 `mdat` payload 作为 `image/jpeg`。
- Node 构造参数 `imageM3u8Name` 控制图片 m3u8 文件名，同时派生 `<name>_init.mp4` 初始化段名称。
- Node 构造参数 `imageOutputWidth`、`imageOutputHeight`、`imageMaxSegmentBytes`、`imageMaxJpegBytes`、`imageMaxCacheBytes` 分别控制图片画布尺寸、完整 fMP4/JPEG payload 大小上限和原生 LRU 缓存字节上限。
- N-API 暴露 `image_m3u8()`、`image_init()` 和异步 `image(index)`；只有 `image(index)` 会触发解码和工作线程创建。

图片 playlist 必须逐项复用 `HlsSegment::index` 和 `duration`。图片 sample 的 PTS 与 duration 从 `start_pts/end_pts` 使用 `av_rescale_q()` 转到 90kHz 时间基，不允许用 `duration` 浮点值反推整数时间戳。

### 模块职责

- `src/HlsImageTrack.cpp/.h`：图片 playlist、独立 decoder session pool、GPU/CPU 帧处理、受限大小 JPEG 编码、fMP4 封装和按字节 LRU 缓存。
- `src/hls_image_task_pool.cpp/.h`：Node 图片 Promise 与专用原生线程之间的桥接；不得把图片解码重新放入 `TsWorker` 或 `TsTaskScheduler`。
- `src/Hls.cpp/.h`：只负责创建图片轨道、在 master 中声明轨道以及转发图片接口；图片实现不得继续堆积到 `Hls.cpp`。
- `src/hls_napi.cpp/.h`：消费已解析的构造配置、创建日志桥接，并在第一次 `image(index)` 时懒创建线程池。
- `src/hls_napi_options.cpp/.h`：集中解析和校验 Node 构造配置；图片画布宽高必须是 2..65535 内的正偶数，其他图片数值配置必须为支持范围内的正整数，JPEG 上限不得高于完整分片上限，缓存上限不得低于完整分片上限。

Node 图片配置的处理链路固定为：

1. `HlsNapiConstructorOptions` 先建立兼容默认值；未传 `options` 或省略单个字段时不得清空或改变对应默认值。
2. `parseHlsConstructorOptions()` 先做逐字段类型、整数性和可转换范围校验，再做 JPEG/分片/缓存的跨字段关系校验；失败时设置 JavaScript `TypeError` 并返回 `false`，`HlsNapi` 必须立即停止构造。
3. `HlsNapi` 只在全部配置合法后创建日志桥和 `Hls`；`imageMaxConcurrency` 留在 N-API 层控制懒创建的图片线程池，其余 `HlsImageConfig` 传入 `Hls`。
4. `Hls` 在视频流、time base 和 `HlsSegment` 边界全部确定后创建 `HlsImageTrack`，把时间轴快照与图片配置快照一次性交给轨道。
5. `HlsImageTrack` 使用同一份配置生成 master `RESOLUTION`、fMP4 init、JPEG payload、最终图片分片及 LRU 缓存，不得在任一消费点重新引入写死常量或不一致的默认值。

### 解码、GPU 与大小约束

图片请求使用独立 `AVFormatContext`/`AVCodecContext`，不得借用或阻塞 TS context pool。seek 后只 flush decoder，通过 `AVSEEK_FLAG_BACKWARD` 定位并丢弃 `start_pts` 之前的 packet，不在 seek 后额外调用 `avformat_flush()`。

硬件后端按运行时能力探测：Windows 优先 QSV、CUDA、D3D11VA，其他平台优先 VAAPI、QSV、CUDA。CUDA/QSV 硬件帧应先通过 `scale_cuda`/`scale_qsv` 缩到预览尺寸，再下载到 CPU，避免传输原始全分辨率帧；没有稳定 GPU 缩放路径时才允许 `av_hwframe_transfer_data()` 后使用 swscale。硬件设备或解码器初始化失败必须自动退回软件解码。

输出画布默认 320x180，可由 Node 构造配置调整，处理时保持原图比例并补黑边。JPEG 使用软件 MJPEG encoder 做质量二分，因为当前 NVIDIA 后端没有 MJPEG encoder，且软件编码更容易执行严格大小控制。完整 `.m4s` 默认不得超过 50KB，JPEG payload 默认不得超过 46KB：JPEG payload 预留 MP4 box 开销，封装后再次检查总字节数；无法压到配置上限时返回明确错误，不得发送超限数据。

### 并发、缓存与生命周期

- `imageMaxConcurrency` 默认值为 1，表示单个 Hls Node 实例最多创建的图片工作线程数；构造、master、图片 playlist 和 init 请求都不能提前创建这些线程，首次及后续图片请求也只按实际排队并发逐个扩容。
- 图片完整分片的原生 LRU 默认上限为 8MiB，可由 `imageMaxCacheBytes` 调整；配置值必须至少能容纳一个最大合法分片。
- 相同分片的并发请求必须 single-flight，后到请求等待首个生成结果，不能重复占用 decoder/GPU。
- decoder session 随图片线程并发按需创建并复用；JPEG fMP4 使用按总字节限制的 LRU，不能缓存全尺寸解码帧。
- 图片分片缓存保存 `shared_ptr<const vector<uint8_t>>`，命中和 single-flight 只复制共享指针，不复制完整 m4s；N-API 通过带 finalizer 的 `Buffer::NewOrCopy` 持有共享指针，支持外部内存 Buffer，运行环境禁止外部 Buffer 时自动回退为一次必要复制。
- 图片 Worker 持有 `shared_ptr<Hls>`，保证 Node `destroy()` 后已提交任务仍可安全结束；Hls 析构前不会销毁正在被图片任务使用的轨道。
- 图片线程通过 `Napi::ThreadSafeFunction` 回到 JS 线程 resolve/reject Promise，后台线程禁止直接操作 JS 对象。

## 本地构建与个人配置

- 构建最低要求为 CMake 3.21，使用 schema version 3 的 Presets；当前为 Ninja 驱动 MinGW GCC，使用 FFmpeg shared SDK 和仓库内 `libnode.dll.a`，不因路径可配置而假设兼容 MSVC。
- `CMakePresets.json` 提交公共配置：`hls-base` 固定 `Ninja`、`${sourceDir}/build`、默认 Release 和编译数据库导出；`hls-build-base` 统一选择 `hls` 目标。不得加入开发者机器的绝对路径。
- `CMakeUserPresets.json.example` 提交个人配置模板，包含继承公共配置的 `local` configure/build presets。`init-local-config.js`（`npm run init:local`）独立于依赖安装创建被 Git 忽略的 `CMakeUserPresets.json`，已有文件或并发创建时不覆盖；其他读写错误以非零退出码报告。环境变量 `FFMPEG_ROOT`、`CC`、`CXX`、`CMAKE_MAKE_PROGRAM` 仅用于首次填充，未提供的字段保留模板默认值。
- 个人配置维护 `FFMPEG_ROOT` 和 C/C++ 编译器路径；编译器默认从 `PATH` 解析，字段只接受可执行文件名称或路径，不接受附带参数的命令字符串。模板省略 `CMAKE_MAKE_PROGRAM`，由 CMake 查找 Ninja；如通过个人配置或初始化环境变量显式设置，必须指向 Ninja，不能指向 Make。旧个人配置中的 Make 路径需手动移除后完整构建，初始化脚本不自动迁移已有文件。个人配置不得覆盖固定的 `build` 输出目录。`CMakeLists.txt` 将 `FFMPEG_ROOT` 声明为不强制覆盖的 `CACHE PATH`，配置阶段拒绝空路径、缺失的 `include/lib/bin` 目录及缺失的 `libavformat/avformat.h`。
- `cmake-build.js` 在清理前检查个人配置存在；完整构建清理项目内 `build`，快速构建保留对象文件，两者均通过 `cmake --preset local` 重新配置，然后只构建一次 `local` build preset。快速构建支持首次配置；更换编译器或生成器必须完整构建。显式 `CMAKE_BUILD_CONFIG` 环境变量覆盖本次配置的 `CMAKE_BUILD_TYPE`，否则遵循 preset。
- `.vscode/c_cpp_properties.json` 同时引用 `build/compile_commands.json` 与 `build-test/compile_commands.json`（cpptools 支持数组并逐文件匹配）获取实际编译器、include、宏与 C++ 标准，不维护个人路径；未生成编译数据库时使用项目相对路径和 C++17 作为基础兜底。
- `build-test` 的编译数据库由 `npm test` 生成（`-DCMAKE_EXPORT_COMPILE_COMMANDS=ON`）。**`test/` 下的源码只出现在这个库里**：`build` 只编译发布目标，所以没有它编辑器解析不了 test 源码里的 FFmpeg / gtest 头文件。首次克隆后跑一次 `npm test` 即可；不要为了 IDE 把测试源码挪进 `src/`，也不要在 `c_cpp_properties.json` 里写 FFmpeg SDK 的绝对路径。
- `package.json` 的 `i` 为 `pnpm --dir . install --ignore-workspace`；在本目录执行 `npm run i` 使用本项目的锁文件与依赖目录，不参与父目录 pnpm workspace，也不调用父目录安装脚本。若生成本地 `.pnpm-store`，该缓存目录由 Git 忽略。`npm i` 不等于执行这个自定义脚本，不要混用说明。
- 配置流程验证包括 `git diff --check`、preset 列举及 `npm run build:q`；验证初始化缺省/环境填充/重复执行、缺失本地文件提示、无效 SDK 拒绝、编译数据库生成与 Git 忽略。纯构建配置调整不改变 TS、字幕和图片接口；媒体回归仍按实际涉及的功能执行。

## 架构文档同步要求

每次修改项目代码、构建配置或运行流程时，都必须同步检查并维护本 `AGENTS.md`。凡是影响项目架构、模块职责、调用关系、数据结构、关键处理流程、外部接口、构建方式、运行约束或验证方法的内容，都应在同一次修改中整理到本文档，确保后续开发可以直接查到当前实现方式和约束。

- 优先把新内容合并到已有的对应章节；只有现有结构无法清晰容纳时才新增章节，避免同一规则散落或重复描述。
- 文档描述的是当前有效架构，不是修改日志。实现被替换后，应同步修正或删除已经过时的说明，不要同时保留互相冲突的新旧方案。
- 记录可复用的设计结论和边界条件，并注明关键类、函数、字段或文件位置；不要只记录某次问题的临时现象或补丁过程。
- 修改完成前，应对照实际代码复核相关章节。纯实现细节未改变现有架构结论时可以不新增条目，但必须确认本文档原有描述仍然准确。

## 不要扩大修改范围

本类问题优先处理 `src/Hls.cpp` 和 `src/Hls.h` 的分片预计算、seek 后 packet 过滤、时间戳转封装、TS flags 和 BSF 流程。分片归属判定与视频 dts 兜底规则集中在 `src/hls_packet_timing.h/.cpp`，新增边界规则改那里并补单测，不要把判断重新散回 `generateSegment()`。除非有独立证据，不要同时修改：

- `src/hls_napi.cpp`、`src/hls_napi.h`
- `src/hls_task_scheduler.cpp`、`src/hls_task_scheduler.h`
- `src/hls_ts_worker.h`
- context pool 的生命周期逻辑
- 字幕解析、WebVTT 生成、N-API Worker 或全局并发调度

如果需求明确涉及新的 Node 接口或独立任务类型，可以修改对应 N-API 文件，但应新增独立模块和调度器，避免改变 TS Worker 与现有全局并发语义。

保持修改范围集中，便于判断画面循环、严重错位和音画不同步问题究竟来自哪一层。

## 关键节点注释要求

主要功能修改和关键节点必须添加**中文注释**，说明完整处理链路中的业务目的、输入预期、失败/短路方式、资源所有权、时间基单位和边界条件。不能只在入口写一条概述后让后续关键转换、校验或消费点依赖读者自行推断。

新增或修改模块时遵循：

- 模块入口注释说明数据从哪里来、成功后交给谁、失败后由哪一层处理；跨 `hls_napi -> Hls -> HlsImageTrack` 的配置或任务链路必须在各层交接点分别注明职责。
- 独立参数解析函数必须说明缺省字段是否保留默认值、接受的类型与转换范围、是否修改输出参数，以及失败时是设置 JS 异常、返回错误还是抛出 C++ 异常。
- 数值上限、缓存容量、线程数和尺寸等配置必须解释限制来源及字段间不变量，不能只注释“检查范围”；涉及 `size_t`、FFmpeg `int` 或 JS safe integer 转换时要注明防截断/溢出的目的。
- 主要编码、封装、缓存和并发修改必须在实际消费配置或改变状态的位置添加中文注释，解释前置校验为何足够以及该处仍需执行的最终兜底检查。
- 注释描述当前有效设计，不记录临时调试过程；简单赋值、显然的 guard 和函数名已经完整表达的动作无需逐行注释。

现有媒体关键节点至少包括：

- 分片起点/终点计算，以及最后一段的结束 PTS 处理
- `AVSEEK_FLAG_BACKWARD` 后丢弃目标 PTS 之前 packet 的逻辑
- 第一个视频关键帧开启分片、视频开始前禁止写音频的逻辑
- 视频关键帧确认前仅暂存起点后的音频、确认后按原顺序回放以及暂存上限
- 白名单外音频在同一 TS Worker 内经过 decoder、resampler、FIFO、AAC encoder 并完整 flush 的逻辑
- PTS/DTS 只做 time_base 转换、不做人工修正的原因，以及缺失 dts 的补齐策略与 skipped 计数的含义
- BSF send/receive/drain 的 packet 所有权和错误处理
- `resend_headers` 与连续 VOD 时间轴的关系
- 字幕从视频 `start_pts/end_pts` 换算时间的逻辑

注释应解释“为什么这样做”，不要只重复代码表面动作。新增日志中的 `actualStartPts`、`targetStartPts`、`startDelta` 等时间字段也要在附近说明单位和诊断目的。

## 原生测试

原生测试只在 `HLS_BUILD_TESTS=ON` 时构建，默认关闭，发布构建与 `build:q` 都不感知。

- 入口：`npm test`（`cmake-test.mjs`）。它在独立的 `build-test/` 目录里 `cmake -G Ninja -DHLS_BUILD_TESTS=ON` 配置、编译并执行 `ctest`，不会碰 `build/`（那里的 `hls.node` 经常被运行中的 Node 进程占用）。`build-test` 已被 Git 忽略。
- 同一次 configure 会导出 `build-test/compile_commands.json`，供 `.vscode/c_cpp_properties.json` 解析 `test/` 下的源码；跑过一次 `npm test` 后编辑器才有测试源码的 IntelliSense。
- 测试框架是 GoogleTest，由 `FetchContent` 浅克隆拉取（首次 configure 需要网络）；`hls/test/CMakeLists.txt` 定义两个目标。
- `hls_packet_timing_test`：纯逻辑单测，只编译 `src/hls_packet_timing.cpp`，覆盖分片归属判定、`hlsBackfillLeadingDts` 的回填/均匀分配/近零锚点/极值溢出边界，以及 dts 兜底策略（含真实故障分片的包序列重放与 open GOP RASL 前导包序列）。
- `hls_media_test`：集成测试，复用 `Hls/HlsAudioTranscoder/HlsImageTrack/FFmpegLog`（不含任何 N-API 模块），对 `test/fixtures/*.mkv` 逐段生成 TS，断言 dts 严格递增、相邻分片视频解码时间线无重叠/无异常大跳跃、无 `non monotonically increasing dts` / `Timestamps are unset` 日志、解码帧数比例 ≥ 0.9；同时覆盖 master/media/image playlist 与图片 fMP4 init 契约、越界索引返回空，以及 `flac-ass.mkv` 的 FLAC→AAC 实时转码（AAC 48kHz 单声道、解码帧数、音视频起点对齐）和 ASS 字幕→WebVTT（覆盖标签/`\N` 换行、跨分片截断与字幕 m3u8）。
- 样本由 `npm run test:fixtures`（`test/fixtures/generate-fixtures.mjs`）用系统 ffmpeg 现场生成：`open-gop.mkv`（CRA + open GOP + B 帧，可复现本类 dts 问题）、`closed-gop.mkv`（常规片源基线）与 `flac-ass.mkv`（FLAC 音频 + ASS 字幕，覆盖转码与字幕链路）。样本体积合计约 900KiB，已入库；换样本时保持 ≤ 15 秒、≤ 640x360。
- 新增分片/时间戳规则时，先写或改单测，再改 `Hls.cpp`；涉及 muxer 行为的改动必须让集成测试在全部分片上通过。

## 验证要求

### 验证范围

按改动面选择验证项，不要每次改动都跑 `npm test` 全量：它会重新配置、编译两个目标并跑完全部用例，开销明显大于改动本身。

- 只改 `hls_packet_timing`（分片归属、dts 兜底）：直接运行 `.\build-test\test\hls_packet_timing_test.exe`，耗时不到 0.1 秒。
- 只改 remux、分片、BSF、音频或图片链路：`ctest --test-dir build-test -R hls_media --output-on-failure`。
- 改动落在被两个目标共同依赖的文件（`Hls.cpp`、`Hls.h`、`hls_packet_timing.*`），或修改 `test/CMakeLists.txt`、`cmake-test.mjs` 时，才执行完整 `npm test`。
- 只改注释、文档或格式化：执行 `git diff --check`；需要确认能编译时跑 `npm run build:q`，不必跑测试。
- 例外：首次克隆、清理过 `build-test/`、或需要重新生成测试源码的编译数据库时，仍要跑一次 `npm test`。

修改后至少执行：

1. `git diff --check`，确认没有空白和补丁格式问题。
2. 使用项目现有的 `npm run build:q` 或等价 CMake 构建，确认 C++ 源文件能够编译；若链接阶段因正在运行的 Node 进程占用 `hls.node` 失败，应记录为环境占用问题并在释放文件后重试。
3. 针对曾出现循环的视频请求连续的 `0.ts`、`1.ts`、`2.ts`、`3.ts`，检查 `actualStartPts`、`targetStartPts`、`startDelta` 是否接近预期；确认相邻分片视频解码时间线不重叠（后段首个视频 dts 晚于前段末帧 dts 且间隔约一帧），首部缺失 dts 回填后无异常负值或大跨度。
4. 同时观察 FFmpeg 是否继续报告 `non monotonically increasing dts`、`pts < dts` 或 `Timestamps are unset`，并优先追查原始 PTS/DTS，而不是恢复全局人工修正。
5. 分片时间戳或 muxer 写入路径变更后，按「验证范围」跑受影响的目标：单测覆盖规则，集成测试在 open GOP / closed GOP 样本上校验每段 dts 严格递增且可解码；只有跨目标改动才跑完整 `npm test`。
6. 音频策略变更后，分别使用白名单和非白名单音频连续生成至少四个 TS；用 `ffprobe` 确认非白名单输出为 AAC、采样率和声道数合理且每段均有音轨，再用 `ffmpeg -map 0:v:0 -map 0:a:0 -f null` 验证连续分片可解码。
7. 图片构造配置变更后覆盖未传配置的默认路径、合法非默认配置，以及错误类型、非整数/奇数尺寸、JPEG 大于分片、缓存小于分片等拒绝路径；确认无效配置在打开媒体和创建线程前抛出 JavaScript `TypeError`。
8. 图片轨道变更后使用 hls.js 1.7 parser 确认 master 被识别为 `imageCodec=mjpg`；用 `ffprobe` 检查 `init.mp4 + N.m4s` 的分辨率等于本次构造配置，codec 为 `mjpg`、仅含单个 key sample，并确认 `mdat` 是完整 JPEG。
9. 至少连续请求两个图片分片，确认每个完整 `.m4s` 不超过 `imageMaxSegmentBytes`、PTS 对应各自 `start_pts`，缓存总量遵守 `imageMaxCacheBytes`，并验证 GPU 可用和软件 fallback 两条路径不会改变 TS 输出。

## N-API 参数与资源限制

- N-API 的 TS、字幕和图片索引统一校验为 `0..INT_MAX` 内的有限整数，避免 Int32Value 截断小数、NaN、Infinity 或超范围输入；媒体是否存在对应分片/字幕流仍由 Hls 查询处理。
- media/subtitle/image 的 playlist 名称限制为非空、最长 128 字节的 ASCII token（字母、数字、点、下划线、连字符），避免 M3U8 引号、换行和路径注入。
- `src/hls_napi_options.cpp/.h` 的产品级上限为：segmentMinDuration 86400 秒、contextPoolSize 64、imageMaxConcurrency 32、globalSegmentConcurrency 64、图片分片/JPEG 上限配置各 16MiB、缓存上限配置 512MiB；这些是配置允许的最大值，不改变默认值。压缩结果和缓存字节限制不等于 decoder、原始帧或所有实例的总内存限制。
- 配置解析不是事务式写入：字段缺省保留默认值，失败时可能已经覆盖部分输出字段；调用方必须检查返回值并停止构造或调度器更新，不能消费失败配置。
- `Hls.configure({ globalSegmentConcurrency })` 写入 `TsTaskScheduler` 单例，是**进程级**配额：影响所有 Hls 实例，重复调用以后者为准，服务端只在模块加载时配置一次。该调度器内部不加锁，所有入口（`configure` / `submit` / `complete`）都必须在 JS 主线程调用；`ts()` 提交与 `AsyncWorker` 回调天然满足这个前提。

## 图片任务生命周期

- 图片任务池维护独立且共享所有权的 `IdleState`；`pending` 覆盖排队、执行和已投递但未在 JS 线程交付的任务，不能用只统计后台执行的 `active_tasks` 代替。
- `destroy()` 先停止图片接单，再等待 TS 与图片任务完成结果交付；`taskFinished()` 只在图片 JS 完成回调中扣减计数并通知等待者。共享状态允许回调晚于 Task 或池对象销毁执行。
- `destroy()` 聚合的是两类空闲通知，成功值为 `Promise.all()` 返回的 `[undefined, undefined]`；单个图片生成错误由原 `image()` Promise 报告。空闲通知不表示用户的 Promise 回调已执行或工作线程已 join，图片池析构才负责 join。

## FFmpeg Context 异常清理

Hls 构造阶段若图片轨道初始化失败，主动关闭已放入 context pool 的 FFmpeg context，避免构造异常泄漏。

## Playlist 缓存与字幕轨道发布

- 图片 playlist 按固定分片快照懒生成，`playlist_mutex` 保护首次完整序列化和后续缓存读取；重复请求只复制已生成数据，不重复遍历轨道和拼接文本。此缓存不触发解码、无需失效策略；字幕 playlist 保持原有按请求生成行为。
- master 的字幕 `URI` 使用 FFmpeg 输入流序号，playlist 与 VTT 分片沿用同一 stream index；字幕轨道的输出顺序和默认标记由现有 master 生成逻辑保持不变。

## TS 时间戳约束

主视频和白名单音频的 TS remux 只执行 `av_packet_rescale_ts()`；PTS/DTS 原样保留，不强制 DTS <= PTS，不做人工重排或修正。B-frame 的 `PTS != DTS` 或 `PTS < DTS` 属于允许输入。非白名单音频的时间戳由 `HlsAudioTranscoder` 按音频输入流、AAC encoder 和输出流各自的 time base 分阶段转换，不适用“原 packet 时间戳原样保留”的 remux 约束。

唯一例外是**主视频 dts 的缺失补齐**，由 `hls_packet_timing.h/.cpp` 的 `hlsBackfillLeadingDts` 与 `HlsDtsTracker` 负责：

- mkv 等容器不存 DTS，seek 后 demuxer 没有前序 packet 可用，最先返回的几个视频包（通常 2 个，open GOP 夹具为 2 个 RASL 前导包）的 `dts` 会是 `AV_NOPTS_VALUE`；后续包恢复出的真实 dts 通常以一个分片为步进单调递增。若首部缺失包被随手推到一个过早的值，`hls.js` 会判定相邻分片解码时间线重叠并平移样本，Chrome MSE 表现为丢帧、`Decoding frame out of order` 和随机访问点告警，因此必须回填正确。
- 首部缺失 dts 的处理：`generateSegment()` 在 `leading_dts_phase` 期间把起点确认后的缺失 dts 视频包暂存（同时暂存这段等待期间的音频，上限 32 个包 / 64MiB 字节），直到遇到第一个带有效 dts 的锚点包。锚点已换算到输出流 time_base 后，`hlsBackfillLeadingDts(anchor_dts, count, frame_step)` 按解码顺序向前回推 `anchor_dts - (count - i) * frame_step`，再逐包写入。首段或负值场景不能产生负 dts（mpegts muxer 会给整段加偏移，破坏跨分片连续时间轴），函数会在 `[0, anchor)` 内均匀分配；空间不足一个 tick 时退回 0、1、2… 连续 tick，由 `HlsDtsTracker` 顺延锚点及后续包。`anchor=0` 的首段输出与旧钳位行为一致。
- 分片读完或达到暂存上限仍没有锚点时，才退回 `HlsDtsTracker` 的缺失 dts 估算：首帧按 `video_reorder_span + 一帧`（构造扫描统计的该片源最大 pts-dts 差）保守提前并钳到 0，其后仍缺失的包只前进 1 个 tick。`HlsDtsTracker::resolve` 保留这条降级路径，不得把它重新用作已有锚点时的首部主路径。
- 真实 dts 回退的处理：抬到 `last_dts + 1`，绝不丢帧；只有当 PTS 已经落在已写时间轴之内、又找不到既不回退也不超过 PTS 的 dts 时才跳过该包（`skipped` 计数），正常片源不会触发。
- 回填/修正/跳过次数会以 debug 日志输出（回填补齐计入 `repaired video dts packets`）；正常片源在首部回填后其余为 0。**不要**据此改写正常递增的 PTS/DTS，也不要用全局修正掩盖 B-frame 的合法重排。

## 预热与懒加载边界

当前原生扩展没有独立的 `warmup()` 或图片预热接口。`Hls` 构造阶段同步完成媒体探测、字幕解码和视频分片边界扫描；TS 数据仍按 `ts(index)` 请求生成。图片 playlist/init 只返回固定元数据，不创建图片线程或 decoder，首次 `image(index)` 请求才启动图片任务池。服务端现有预热行为仅是 `HlsManage` 在 TS 请求后异步预加载后续 TS，不改变原生公开接口。
