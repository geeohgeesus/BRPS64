#ifndef SAR_RENDER_EXTENT_H
#define SAR_RENDER_EXTENT_H

static inline int sar_output_size_supported(unsigned width, unsigned height) {
    return (width == 1280 && height == 720) || (width == 1920 && height == 1080);
}

static inline int sar_render_height(int requested) {
    return requested == 720 ? 720 : 1080;
}

static inline int sar_render_width(int height) { return sar_render_height(height) * 16 / 9; }
#endif
