# 原生测试：单元测试只编译纯逻辑模块，集成测试复用 Hls 的 remux 链路。
# 两个目标都只在 HLS_BUILD_TESTS=ON 时创建，发布构建不感知这些文件。

# ---- 单元测试：分片归属与 dts 兜底（不依赖 FFmpeg 链接） ----
add_executable(hls_packet_timing_test
    unit/hls_packet_timing_test.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/hls_packet_timing.cpp
)
target_include_directories(hls_packet_timing_test PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src
    ${FFMPEG_ROOT}/include
)
target_link_libraries(hls_packet_timing_test PRIVATE GTest::gtest_main)
add_test(NAME hls_packet_timing COMMAND hls_packet_timing_test)

# ---- 集成测试：真实 remux 链路 + 小样本 mkv ----
# 复用 Hls/HlsAudioTranscoder/HlsImageTrack/FFmpegLog，但不引入任何 N-API 模块，
# 所以不需要 libnode，测试进程与 Node 完全解耦。
add_library(hls_media STATIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/Hls.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/HlsAudioTranscoder.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/HlsImageTrack.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/FFmpegLog.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/hls_packet_timing.cpp
)
target_include_directories(hls_media PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../src)
target_link_libraries(hls_media PUBLIC
    avformat
    avcodec
    avutil
    swresample
    avfilter
    swscale
)

add_executable(hls_media_test integration/hls_media_test.cpp)
target_compile_definitions(hls_media_test PRIVATE
    HLS_TEST_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures"
)
target_link_libraries(hls_media_test PRIVATE hls_media GTest::gtest_main)
add_custom_command(TARGET hls_media_test POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
    "${FFMPEG_ROOT}/bin"
    $<TARGET_FILE_DIR:hls_media_test>
)
add_test(NAME hls_media COMMAND hls_media_test)
# 并发用例会在计数漏减时阻塞在析构里的 active_ts_cv 上；用超时把"挂起"变成明确的失败。
set_tests_properties(hls_media PROPERTIES TIMEOUT 120)
