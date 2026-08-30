#pragma once

#include <cstddef>

struct HlsImageConfig {
    int output_width = 320;
    int output_height = 180;
    size_t max_segment_bytes = 50 * 1024;
    size_t max_jpeg_bytes = 46 * 1024;
    size_t max_cache_bytes = 8 * 1024 * 1024;
};
