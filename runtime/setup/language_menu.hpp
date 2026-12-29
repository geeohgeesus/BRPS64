#pragma once
#include "language_screen.hpp"

namespace barrel_setup {
class LanguageMenu {
    static constexpr unsigned up = 0x10, right = 0x20, down = 0x40, left = 0x80;
    static constexpr unsigned circle = 0x2000, cross = 0x4000;
    SetupScreen screen;
    unsigned cursor = BR_LANG_AUTO;
    bool save_failed = false, armed = false;

public:
    bool needs_selection(const char *root, int system_id) {
        if (br_language_load(root, system_id)) return false;
        cursor = br_language_choice();
        save_failed = armed = false;
        return true;
    }

    bool input(const char *root, unsigned buttons, unsigned pressed) {
        // A held X from PS5 Home must not select a language.
        if (!(buttons & cross)) armed = true;
        if (!armed) pressed &= ~cross;
        if (pressed & (up | down | left | right)) {
            save_failed = false;
            if (pressed & up) cursor = (cursor + BR_LANG_COUNT - 1) % BR_LANG_COUNT;
            else if (pressed & down) cursor = (cursor + 1) % BR_LANG_COUNT;
            else if (pressed & left) cursor = cursor > SetupScreen::page ? cursor - SetupScreen::page : 0;
            else cursor = std::min(unsigned(BR_LANG_COUNT - 1), cursor + SetupScreen::page);
        } else if (pressed & cross) {
            save_failed = !br_language_select(root, cursor, 1);
            if (!save_failed) { screen.release(); return true; }
        } else if (pressed & circle) {
            if (save_failed) {
                screen.release();
                return br_language_select(root, cursor, 0);
            }
            cursor = br_language_choice();
        }
        return false;
    }

    const uint32_t *draw() { return screen.render(cursor, save_failed); }
};
} // namespace barrel_setup
