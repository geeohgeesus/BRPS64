#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "boot_progress.h"

namespace sar_boot_ui {
constexpr int width = 640, height = 360;
using Color = uint32_t;
constexpr Color ink = 0xff080f1b, paper = 0xffebf5fa, pale = 0xffa5c1d2;
constexpr Color mint = 0xff72edd2, dim = 0xff284858;
constexpr uint8_t alphabet[][7] = {
    {14, 17, 19, 21, 25, 17, 14}, {4, 12, 4, 4, 4, 4, 14},      {14, 17, 1, 2, 4, 8, 31},
    {30, 1, 1, 14, 1, 1, 30},     {2, 6, 10, 18, 31, 2, 2},     {31, 16, 16, 30, 1, 1, 30},
    {6, 8, 16, 30, 17, 17, 14},   {31, 1, 2, 4, 8, 8, 8},       {14, 17, 17, 14, 17, 17, 14},
    {14, 17, 17, 15, 1, 2, 12},   {14, 17, 17, 31, 17, 17, 17}, {30, 17, 17, 30, 17, 17, 30},
    {15, 16, 16, 16, 16, 16, 15}, {30, 17, 17, 17, 17, 17, 30}, {31, 16, 16, 30, 16, 16, 31},
    {31, 16, 16, 30, 16, 16, 16}, {15, 16, 16, 23, 17, 17, 15}, {17, 17, 17, 31, 17, 17, 17},
    {14, 4, 4, 4, 4, 4, 14},      {7, 2, 2, 2, 2, 18, 12},      {17, 18, 20, 24, 20, 18, 17},
    {16, 16, 16, 16, 16, 16, 31}, {17, 27, 21, 21, 17, 17, 17}, {17, 25, 25, 21, 19, 19, 17},
    {14, 17, 17, 17, 17, 17, 14}, {30, 17, 17, 30, 16, 16, 16}, {14, 17, 17, 17, 21, 18, 13},
    {30, 17, 17, 30, 20, 18, 17}, {15, 16, 16, 14, 1, 1, 30},   {31, 4, 4, 4, 4, 4, 4},
    {17, 17, 17, 17, 17, 17, 14}, {17, 17, 17, 17, 17, 10, 4},  {17, 17, 17, 21, 21, 27, 17},
    {17, 17, 10, 4, 10, 17, 17},  {17, 17, 10, 4, 4, 4, 4},     {31, 1, 2, 4, 8, 16, 31},
    {25, 26, 2, 4, 8, 11, 19}, {0,0,0,0,0,0,4}, {0,0,0,31,0,0,0},
    {0,0,0,0,0,0,31}, {1,2,2,4,8,8,16}};
struct Canvas {
    Color pixels[height][width]{};
    void point(int x, int y, Color c) {
        if (unsigned(x) < width && unsigned(y) < height)
            pixels[y][x] = c;
    }
    void bar(int x, int y, int w, int h, Color c) {
        for (int j = std::max(0, y); j < std::min(height, y + h); ++j)
            std::fill(pixels[j] + std::clamp(x, 0, width), pixels[j] + std::clamp(x + w, 0, width), c);
    }
    void line(int x, int y, int x2, int y2, Color c) {
        int dx = std::abs(x2 - x), sx = x < x2 ? 1 : -1, dy = -std::abs(y2 - y), sy = y < y2 ? 1 : -1,
            err = dx + dy;
        for (;;) {
            point(x, y, c);
            if (x == x2 && y == y2)
                break;
            int e = 2 * err;
            if (e >= dy) {
                err += dy;
                x += sx;
            }
            if (e <= dx) {
                err += dx;
                y += sy;
            }
        }
    }
    void text(int x, int y, const char *s, int scale, Color c) {
        for (; *s; ++s, x += 6 * scale) {
            int i = *s >= '0' && *s <= '9'   ? *s - '0'
                    : *s >= 'A' && *s <= 'Z' ? 10 + *s - 'A'
                    : *s == '%'              ? 36
                    : *s == '.'              ? 37
                    : *s == '-'              ? 38
                    : *s == '_'              ? 39
                    : *s == '/'              ? 40
                                             : -1;
            if (i < 0)
                continue;
            for (int row = 0; row < 7; ++row)
                for (int k = 0; k < 5; ++k)
                    if (alphabet[i][row] & (16 >> k))
                        bar(x + k * scale, y + row * scale, scale, scale, c);
        }
    }
};

inline Color mix(Color a, Color b, unsigned alpha);

inline void copy_frame(Color *dest, uint32_t w, uint32_t h, bool rgba, const Canvas &canvas,
                       const Color *hd) {
    const unsigned sw = hd ? 1920u : width, sh = hd ? 1080u : height;
    // Average the 3:2 footprint at 720p so thin glyphs and rules survive.
    if (hd && w == 1280 && h == 720) {
        for (unsigned y = 0; y < h; ++y) {
            auto src = hd + (y + y/2) * sw;
            unsigned fy = y & 1 ? 170 : 85;
            for (unsigned x = 0; x < w; ++x) {
                unsigned sx = x + x/2, fx = x & 1 ? 170 : 85;
                Color c = mix(mix(src[sx], src[sx+1], fx),
                              mix(src[sw+sx], src[sw+sx+1], fx), fy);
                *dest++ = rgba ? ((c & 0xff00ff00) | ((c >> 16) & 255) | ((c & 255) << 16)) : c;
            }
        }
        return;
    }
    uint32_t last_y = ~0u;
    for (uint32_t y = 0; y < h; ++y) {
        const uint32_t sy = y * sh / h;
        auto *row = dest + size_t(y) * w;
        const Color *src = hd ? hd + sy * sw : canvas.pixels[sy];
        if (sy == last_y) {
            std::memcpy(row, row - w, w * sizeof(Color));
            continue;
        }
        if (w == sw && !rgba) {
            std::memcpy(row, src, w * sizeof(Color));
        } else {
            for (uint32_t x = 0; x < w; ++x) {
                const Color c = src[x * sw / w];
                row[x] = rgba ? ((c & 0xff00ff00) | ((c >> 16) & 255) | ((c & 255) << 16)) : c;
            }
        }
        last_y = sy;
    }
}

// Setup draws run on the same thread that reads and links the game.
// Skip a redraw if it would have to wait for a busy buffer or display.
struct ProgressPresent {
    const bool setup;
    constexpr ProgressPresent(bool boot_only, SarBootPhase phase)
        : setup(boot_only && phase == SAR_BOOT_SETUP) {}
    constexpr uint64_t acquire_timeout() const { return setup ? 0 : UINT64_MAX; }
    template<class Done>
    bool ready(bool lost, uint64_t submitted, Done done) const {
        return !setup || (!lost && (!submitted || done() >= submitted));
    }
};

inline int percent(uint64_t done, uint64_t total) {
    if (!total)
        return -1;
    if (done >= total)
        return 100;
    return int(100.0 * (double(done) / double(total)));
}

// Produced from the same image used for pic0.dds and pic1.dds.
extern "C" const Color brps64_boot_image[height][width];

inline void backdrop(Canvas &c) { std::memcpy(c.pixels, brps64_boot_image, sizeof c.pixels); }

inline Color mix(Color a, Color b, unsigned alpha) {
    const unsigned inv = 255 - alpha;
    const auto channel = [&](unsigned shift) {
        return ((((a >> shift) & 255) * inv + ((b >> shift) & 255) * alpha + 127) / 255) << shift;
    };
    return 0xff000000u | channel(16) | channel(8) | channel(0);
}

inline void shade(Canvas &c, int first_row, unsigned strength) {
    for (int y = first_row; y < height; ++y)
        for (Color &p : c.pixels[y]) p = mix(p, ink, strength);
}

inline void flight_progress(Canvas &c, int left, int right, int base_y, int pct, unsigned tick) {
    // A shallow orbital arc. Only measured progress fills the track.
    const int span = right - left;
    auto arc = [&](int x) {
        const int d = 2 * (x - left) - span;
        return base_y + 7 * d * d / (span * span);
    };
    const int edge = pct < 0 ? left - 1 : left + span * std::clamp(pct, 0, 100) / 100;
    for (int x = left; x <= right; ++x) {
        const int y = arc(x);
        const unsigned blend = unsigned(x - left) * 255 / span;
        c.point(x, y + 2, 0xff112338);
        c.point(x, y + 1, x < edge ? mix(0xff248bab, 0xffba9368, blend) : 0xff23455a);
        c.point(x, y, x < edge ? mix(0xff78d8f2, 0xffffce8c, blend) : 0xff54748a);
    }
    for (int i = 0; i <= 8; ++i) {
        const int x = left + span * i / 8;
        c.bar(x, arc(x) + 4, 1, i % 4 == 0 ? 4 : 2, x < edge ? 0xff9dbdca : 0xff4a697c);
    }
    const unsigned cycle = tick % 96;
    const int x = pct < 0 ? left + span * int(cycle < 48 ? cycle : 96 - cycle) / 48 : edge;
    const int y = arc(x);
    for (int radius = 4; radius > 0; --radius) {
        c.point(x - radius, y, mix(0xffffd299, c.pixels[y][x - radius], unsigned(radius) * 42));
        c.point(x + radius, y, mix(0xffffd299, c.pixels[y][x + radius], unsigned(radius) * 42));
    }
    c.bar(x, y - 2, 1, 5, 0xffffc982);
    c.bar(x - 1, y, 3, 1, 0xfffff5d8);
}

inline void paint(Canvas &c, SarBootPhase phase, int pct, unsigned animation, uint64_t mib) {
    backdrop(c);
    static const char *const labels[] = {
        "STARTING FLIGHT SYSTEMS", "READING GAME CODE",      "LINKING GAME CODE",
        "INDEXING GAME FILES",     "LOADING GAME MODULES",   "LINKING MODULES",
        "STARTING GAME ENGINE",    "LOADING STARTUP ASSETS", "GAME COULD NOT START"};
    constexpr int left = 118, right = width - left;
    c.text(left, 122, labels[phase], 1, paper);
    char amount[32] = {};
    if (pct >= 0) {
        std::snprintf(amount, sizeof amount, "%d%%", pct);
    } else if (phase == SAR_BOOT_ASSETS && mib) {
        std::snprintf(amount, sizeof amount, "%llu MIB READ", (unsigned long long)mib);
    }
    c.text(right - int(std::strlen(amount)) * 6 + 1, 122, amount, 1, 0xffffd29a);
    if (phase != SAR_BOOT_ERROR) flight_progress(c, left, right, 138, pct, animation);
}
} // namespace sar_boot_ui
