## HLS

### 本地开发配置

构建要求：Node.js、pnpm、CMake 3.21 或更高版本、Ninja、MinGW GCC 工具链，以及包含 `include`、`lib`、`bin` 的 FFmpeg shared SDK。当前使用 Ninja 驱动 MinGW GCC 编译，并链接仓库内的 `libnode.dll.a`，不代表支持 MSVC。

Preset 是 CMake 的命名配置：`CMakePresets.json` 提交公共生成器、构建目录和编译选项；`CMakeUserPresets.json` 保存个人路径并被 Git 忽略。个人配置继承公共配置，编译产物固定放在 `build`，不要在个人配置中覆盖 `binaryDir`。

在本目录执行：

```sh
npm run i
npm run init:local
```

`npm run i` 使用项目已有的 pnpm 下载当前包依赖，显式指定当前目录并通过 `--ignore-workspace` 忽略父目录的 pnpm workspace，继续使用本目录的 `pnpm-lock.yaml` 和 `node_modules`。它不会调用父目录的安装脚本；若 pnpm 生成本地 `.pnpm-store`，该缓存目录也被 Git 忽略。注意 `npm i` 是 npm 内置安装命令，不是这里的 `i` 脚本。

初始化脚本不依赖第三方包，也可单独运行 `node init-local-config.js`。它根据 `CMakeUserPresets.json.example` 创建个人配置，重复执行不覆盖已有文件；首次运行时可用环境变量 `FFMPEG_ROOT`、`CC`、`CXX`、`CMAKE_MAKE_PROGRAM` 填入对应字段，否则保留模板默认值。`CC` / `CXX` 只接受可执行文件名称或路径，不应包含额外编译参数。

编辑生成的 `CMakeUserPresets.json`：

- `FFMPEG_ROOT`：必填，FFmpeg shared SDK 根目录，而非 `include` 子目录。
- `CMAKE_C_COMPILER` / `CMAKE_CXX_COMPILER`：默认 `gcc` / `g++`；不在 `PATH` 时改为完整路径。
- `CMAKE_MAKE_PROGRAM`：默认省略，由 CMake 从 `PATH` 查找 Ninja；需要指定位置时，在个人配置中添加该字段并填写 `ninja.exe` 的完整路径，不能指向 `mingw32-make`。
- Windows JSON 路径建议使用 `/`，使用反斜杠时必须写为 `\\`。

```sh
npm run build
npm run build:q
```

完整构建清理 `build` 后配置和编译；快速构建重新配置但保留对象文件，也支持首次构建。更换编译器或生成器后使用完整构建。默认构建类型为 Release，可在个人 preset 中覆盖 `CMAKE_BUILD_TYPE`；原有 `CMAKE_BUILD_CONFIG` 环境变量仍可在单次脚本调用中优先覆盖它。

已有个人配置如果保留了旧 Make 工具路径，应先删除对应的 `CMAKE_MAKE_PROGRAM` 字段，再执行 `npm run build`；初始化脚本不会覆盖或迁移已有个人配置。

也可直接执行 `cmake --preset local` 和 `cmake --build --preset local`。VS Code C/C++ 扩展读取配置阶段生成的 `build/compile_commands.json`，从实际编译命令获取编译器、头文件路径、宏和 C++ 标准，无需再维护个人编辑器路径；首次配置前只能使用基础 IntelliSense 配置。

验证配置变更时执行 `git diff --check`、`cmake --list-presets=all` 和 `npm run build:q`；确认重复初始化不改写个人配置，缺失或无效 FFmpeg 路径会在配置阶段报错，且 `git status` 不显示个人配置和编译数据库。

### 媒体处理流程

```
                    输入 MP4 / MKV
                           │
                           ▼
                 avformat_find_stream_info
                           │
              ┌────────────┴────────────┐
              │                         │
              ▼                         ▼
           主视频                       字幕
              │                         │
              ▼                         ▼
        扫描所有 KEY                    解析
              │                         │
              ▼                         ▼
       ┌──────────────┐          SubtitleTrack
       │ HlsSegment[] │                │
       └──────┬───────┘                │
              │                        │
      ┌───────┴────────┐               │
      │                │               │
      ▼                ▼               ▼
 start_pts          end_pts        VTT segments
      │                │               │
      └───────┬────────┘               │
              │                        │
              ▼                        ▼
          media.m3u8              subtitle.m3u8
              │
              │ 请求 N.ts
              ▼
        acquireCtx()
              │
              ▼
    avformat_seek_file()
      BACKWARD
              │
              ▼
     可能落在更早 KEY
              │
              ▼
    丢弃 pkt.pts < start_pts
              │
              ▼
      等待真正的 KEY
              │
              ▼
       video_started
              │
       ┌──────┴──────┐
       │             │
      Video         Audio
       │             │
       ▼             │
      BSF            │
       │             │
       └──────┬──────┘
              ▼
    av_packet_rescale_ts()
              │
              ▼
       MPEG-TS muxer
              │
              ▼
        memory buffer
              │
              ▼
          Node Buffer
```
