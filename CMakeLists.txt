cmake_minimum_required(VERSION 3.21)
project(hls LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 个人 SDK 路径由本地 preset 或 -D 传入；缓存声明不覆盖用户选择，缺失时在编译前失败。
set(FFMPEG_ROOT "" CACHE PATH "FFmpeg shared SDK root (include, lib, bin)")
if(NOT FFMPEG_ROOT)
    message(FATAL_ERROR "Set FFMPEG_ROOT in CMakeUserPresets.json; run npm run init:local first.")
endif()
foreach(FFMPEG_DIRECTORY include lib bin)
    if(NOT IS_DIRECTORY "${FFMPEG_ROOT}/${FFMPEG_DIRECTORY}")
        message(FATAL_ERROR "FFMPEG_ROOT is missing directory: ${FFMPEG_ROOT}/${FFMPEG_DIRECTORY}")
    endif()
endforeach()
if(NOT EXISTS "${FFMPEG_ROOT}/include/libavformat/avformat.h")
    message(FATAL_ERROR "FFMPEG_ROOT must point to a shared SDK with FFmpeg development headers.")
endif()

include_directories("${FFMPEG_ROOT}/include")
link_directories("${FFMPEG_ROOT}/lib")

# ==========
# Node addon 头文件路径
# ==========
execute_process(
    COMMAND node -p "require('node-addon-api').include"
    OUTPUT_VARIABLE NODE_ADDON_API_DIR
)

# 去掉换行
string(REPLACE "\n" "" NODE_ADDON_API_DIR "${NODE_ADDON_API_DIR}")
# 去掉引号
string(REPLACE "\"" "" NODE_ADDON_API_DIR "${NODE_ADDON_API_DIR}")

message(STATUS "node-addon-api include: ${NODE_ADDON_API_DIR}")

add_definitions(-DNAPI_VERSION=8)

# =========
# 引入需要的库
# =========
add_library(hls SHARED
    src/Hls.cpp
    src/HlsAudioTranscoder.cpp
    src/FFmpegLog.cpp
    src/hls_packet_timing.cpp
    src/hls_napi.cpp
    src/hls_napi_options.cpp
    src/hls_task_scheduler.cpp
    src/HlsImageTrack.cpp
    src/hls_image_task_pool.cpp
)

# Node addon 后缀 & 前缀
set_target_properties(hls PROPERTIES
    PREFIX ""
    SUFFIX ".node"
)

target_include_directories(hls PRIVATE
    ${NODE_ADDON_API_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/node
)

# libnode.dll.a 是从 node.exe 编译而来
target_link_libraries(hls
    avformat
    avcodec
    avutil
    swresample
    avfilter
    swscale
    ${CMAKE_CURRENT_SOURCE_DIR}/libnode.dll.a
)

# =========================
# Copy FFmpeg DLLs
# =========================
add_custom_command(TARGET hls POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
    "${FFMPEG_ROOT}/bin"
    $<TARGET_FILE_DIR:hls>
)

# =========================
# 原生测试（默认关闭，不进入发布构建）
# =========================
# 单测/集成测试需要 GoogleTest，configure 阶段会从 GitHub 拉取（浅克隆）。
# 发布构建不打开这个开关，因此 `npm run build` / `build:q` 不受影响。
option(HLS_BUILD_TESTS "Build native unit/integration tests (requires network for GoogleTest)" OFF)
if(HLS_BUILD_TESTS)
    enable_testing()

    include(FetchContent)
    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG v1.17.0
        GIT_SHALLOW TRUE
    )
    FetchContent_MakeAvailable(googletest)

    add_subdirectory(test)
endif()

