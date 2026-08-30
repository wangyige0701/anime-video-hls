#pragma once

#include <cstddef>

// 图片轨道的运行配置快照。默认值保持原有输出行为，Node 层覆盖这些字段前必须完成类型、
// 范围及字段关系校验；HlsImageTrack 只消费可信配置，不再重复理解 JavaScript 参数。
struct HlsImageConfig {
    // 输出画布尺寸，同时写入 master 的 RESOLUTION、fMP4 初始化段和 MJPEG 编码器。
    int output_width = 320;
    int output_height = 180;

    // max_segment_bytes 限制最终 moof + mdat，max_jpeg_bytes 限制封装前的 JPEG payload。
    // 两者分开配置是为了给 MP4 box 预留空间，并在封装后保留最终硬限制。
    size_t max_segment_bytes = 50 * 1024;
    size_t max_jpeg_bytes = 46 * 1024;

    // 仅统计缓存中的完整 m4s 字节数，不包含 decoder、AVFrame 或正在生成的数据。
    size_t max_cache_bytes = 8 * 1024 * 1024;
};
