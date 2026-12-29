#pragma once
#include "game_language.h"
#include "ps5host.h"
#include "../graphics/sar_boot_ui.h"
#include <memory>
#include <string>

extern "C" const uint8_t brps64_language_art[];

namespace barrel_setup {
// Packed by builder/language_art.py. The background and chrome are BGRA,
// the words are alpha masks tinted for normal or selected rows.
class SetupScreen {
    using Color = sar_boot_ui::Color;
    struct Sprite {
        uint32_t offset;
        uint16_t x, y, w, h;
    };
    struct Entry { Sprite name, detail, system_name, number; };
    struct Glyph {
        uint32_t offset;
        uint16_t w, h;
        int8_t dx, dy;
        uint16_t advance;
    };
    struct Layout {
        Sprite background, highlight, normal, error;
        Entry option[BR_LANG_COUNT];
        Sprite total, title[8], steps[8], four, check, cancel, retry, older, fallback;
        Glyph glyphs[95];
    };
    static_assert(sizeof(Layout) == 12 * (27 + BR_LANG_COUNT * 4 + 95) && BR_LANG_COUNT == 17);
    const Layout &artwork() const {
        static const Layout data = [] {
            Layout layout;
            std::memcpy(&layout, brps64_language_art, sizeof layout);
            return layout;
        }();
        return data;
    }
    static constexpr unsigned width = 1920, height = 1080;
    std::unique_ptr<Color[]> pixels;
    unsigned last = ~0u;

    void layer(Sprite sprite, int dy = 0, Color tint = 0) {
        const auto *src = brps64_language_art + sizeof(Layout) + sprite.offset;
        for (unsigned y = 0; y < sprite.h; ++y) {
            auto *out = pixels.get() + (sprite.y + dy + y) * width + sprite.x;
            for (unsigned x = 0; x < sprite.w; ++x) {
                Color color = tint;
                if (!color) {
                    std::memcpy(&color, src, sizeof color);
                    src += sizeof color;
                }
                unsigned alpha = tint ? *src++ : color >> 24;
                if (alpha) out[x] = alpha == 255 ? color : sar_boot_ui::mix(out[x], color, alpha);
            }
        }
    }

    static constexpr Color paper = 0xffeef6ff, gold = 0xffffcf90, pale = 0xffb0c8e4;
    const Layout &begin() {
        const auto &art = artwork();
        if (!pixels) pixels.reset(new Color[width * height]);
        std::memcpy(pixels.get(), brps64_language_art + sizeof(Layout) + art.background.offset,
                    sizeof(Color) * width * height);
        last = ~0u;
        return art;
    }
    void line(int x, int y, int length, Color color) {
        std::fill_n(pixels.get() + y * width + x, length, color);
    }
    void separators(int rows) {
        for (int i=1; i<rows; ++i) line(164, 215 + i * 90, 600, 0xff233752);
    }
    // Only status text is dynamic. Render the fixed labels from complete
    // shaped masks, and keep even a long diagnostic inside the left panel.
    void text(const std::string &value, int x, int baseline, Color color, int limit=664, bool right=false) {
        const auto &font = artwork().glyphs;
        std::string s;
        int length = 0;
        for (unsigned char c : value) {
            if ((c & 0xc0) == 0x80) continue;
            if (c < 32 || c > 126) c = '?';
            if (length + font[c-32].advance > limit) {
                int dots = 3 * font['.'-32].advance;
                while (!s.empty() && length + dots > limit) {
                    length -= font[s.back()-32].advance;
                    s.pop_back();
                }
                s += "...";
                length += dots;
                break;
            }
            s += char(c);
            length += font[c-32].advance;
        }
        if (right) x -= length;
        for (char c : s) {
            const Glyph &g = font[c-32];
            if (g.h) layer({g.offset, uint16_t(x + g.dx), uint16_t(baseline + g.dy), g.w, g.h}, 0, color);
            x += g.advance;
        }
    }
    void track(int percent, unsigned tick) {
        constexpr int x = 121, y = 788, span = 660;
        const int end = percent < 0 ? 0 : span * std::clamp(percent,0,100) / 100;
        for (int i=0; i<10; ++i) {
            line(x - i/3, y+i, span, 0xff213c57);
            line(x - i/3, y+i, end, 0xff89d9ff);
        }
        const int t = int(tick % 48);
        const int mark = percent < 0 ? span * (t > 24 ? 48 - t : t) / 24 : end;
        for (int i=0; i<18; ++i)
            line(x + mark - i/3 - 2, y+i-4, 6, gold);
    }

public:
    enum Title { Language, Setup, Load, Files, Stopped, Settings, Failed, Paused };
    const Color *progress(Title title, int step, int percent, const std::string &phase,
                          const std::string &detail, unsigned tick) {
        const auto &art = begin();
        layer(art.title[title], 0, paper);
        if (title == Settings) {
            text("Adding the language setting", 120, 282, gold);
            text("Your saved game will stay in place.", 120, 348, pale);
        } else {
            step = std::clamp(step, 0, 3);
            layer(art.option[step].number, 0, gold);
            layer(art.four, 0, 0xff9bb7d3);
            separators(4);
            layer(art.highlight, step * 90);
            for (int i=0; i<4; ++i) {
                layer(art.steps[(title == Load ? 4 : 0) + i], i*90, i==step ? 0xff0a1c33 : i<step ? paper : pale);
                if (i<step) layer(art.check, i*90, 0xff8dd7ff);
            }
            if (percent >= 0) text(std::to_string(percent) + "%", 738, 272 + step*90, 0xff152c46, 110, true);
        }
        text(phase, 120, 655, paper);
        text(detail, 120, 709, pale);
        track(percent, tick);
        if (title != Load) layer(art.cancel);
        return pixels.get();
    }
    const Color *notice(Title title, const std::string &reason, bool fallback) {
        const auto &art = begin();
        layer(art.title[title], 0, paper);
        int length = 0;
        size_t split = std::string::npos;
        for (size_t i=0; i<reason.size(); ++i) {
            const unsigned char c = reason[i];
            if (c == ' ') split = i;
            length += art.glyphs[(c >= 32 && c <= 126 ? c : '?') - 32].advance;
            if (length > 664) break;
        }
        if (length > 664 && split != std::string::npos) {
            text(reason.substr(0, split), 119, 267, gold);
            text(reason.substr(split + 1), 119, 317, gold);
        } else {
            text(reason, 119, 277, gold);
        }
        if (title == Files) {
            text("Put the game and update 1.2.0 in", 119, 394, paper);
            text("/data/homebrew/PPSA96464/", 119, 448, 0xff8dd7ff);
            text("Keep the .nup files beside eboot.bin.", 119, 550, pale);
            text("A combined .nup works too.", 119, 602, pale);
        } else if (title == Settings) {
            text("Rebuild to add the language setting", 119, 398, paper);
            text("or play with the previous controls.", 119, 452, pale);
        } else if (title == Paused) {
            text("Completed files will be reused.", 119, 398, pale);
        } else {
            text("Check the boot log for details.", 119, 398, pale);
            text(std::string(host_data_root()) + "/logs/", 119, 452, 0xff8dd7ff);
        }
        if (title != Failed)
            layer(title == Settings ? art.older : fallback ? art.fallback : art.retry);
        return pixels.get();
    }
    static constexpr unsigned page = 7;
    void release() { pixels.reset(); last = ~0u; }
    const Color *render(unsigned index, bool failed) {
        const unsigned system = unsigned(br_system_language() - br_languages);
        const unsigned key = (index << 8) | (system << 1) | unsigned(failed);
        if (last == key) return pixels.get();
        const auto &art = begin();
        layer(art.title[Language], 0, paper);
        separators(page);
        for (int y=222; y<=838; ++y) line(820, y, 2, 0xff3f648b);
        const unsigned top = std::clamp(int(index) - int(page / 2), 0, BR_LANG_COUNT - int(page));
        layer(art.highlight, 90 * (index - top));
        for (unsigned i = top; i < top + page; ++i) {
            const auto &entry = art.option[i];
            bool focus = i == index;
            int dy = int(i - top) * 90;
            layer(entry.name, dy, focus ? 0xff0a1c33 : 0xffeef6ff);
            layer(i == BR_LANG_AUTO ? art.option[system].system_name : entry.detail,
                  dy, focus ? 0xff303e53 : 0xffb0c8e4);
        }
        layer(art.option[index].number, 0, 0xffffcf90);
        layer(art.total, 0, 0xff9bb7d3);
        layer(failed ? art.error : art.normal);
        constexpr int length = 616 * page / BR_LANG_COUNT;
        int start = 222 + top * (616 - length) / (BR_LANG_COUNT - page);
        for (int y = start; y < start + length; ++y)
            std::fill_n(pixels.get() + y * width + 818, 5, 0xff8dd7ff);
        last = key;
        return pixels.get();
    }
};
} // namespace barrel_setup
