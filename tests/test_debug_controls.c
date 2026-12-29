#include "../games/spaceanimals/debug_menu.h"
#include "game_language.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static const char *root;
static int resize_events;
void ipc_display_resolution_changed(void) { ++resize_events; }
const char *host_data_root(void) { return root; }
int host_ini_int(const char *key, int fallback) { (void)key; return fallback; }
void host_log(const char *tag, const char *fmt, ...) { (void)tag; (void)fmt; }

int main(int argc, char **argv) {
    assert(argc == 2);
    root = argv[1];
    assert(!br_language_load(root, 0));
    assert(!strcmp(br_game_language()->code, "ja"));
    assert(!strcmp(barrel_native_caption(BrLanguageRow), "FOLLOW PS5"));
    barrel_native_adjust(BrLanguageRow, -1);
    assert(!strcmp(br_game_language()->code, "ja"));
    assert(!strcmp(barrel_native_caption(BrLanguageRow), br_languages[BR_LANG_COUNT - 1].label));
    assert(br_language_load(root, 1) && !strcmp(br_game_language()->code, "zh-Hant"));
    for (unsigned i = 0; i < BR_LANG_COUNT; ++i) {
        unsigned before = barrel_native_revision();
        barrel_native_adjust(BrLanguageRow, 1);
        assert(barrel_native_revision() != before && br_language_choice() == i);
        assert(!strcmp(br_game_language()->code, "zh-Hant"));
        assert(!strcmp(barrel_native_caption(BrLanguageRow), br_languages[i].label));
    }
    root = "";
    barrel_native_adjust(BrLanguageRow, 1);
    assert(!strcmp(barrel_native_caption(BrLanguageRow), "Save failed"));
    assert(br_language_choice() == BR_LANG_COUNT - 1);
    root = argv[1];
    barrel_native_adjust(BrLanguageRow, 1);
    assert(!strcmp(barrel_native_caption(BrLanguageRow), "FOLLOW PS5"));
    assert(br_language_load(root, 17) && !strcmp(br_game_language()->code, "pt-BR"));
    assert(br_language_load(root, 99) && !strcmp(br_game_language()->code, "en-US"));
    assert(!resize_events && !barrel_cheat_mask());
    barrel_debug_init();
    BarrelMode modes[] = {{3840,2160,120000}, {2560,1440,60000}, {1920,1080,60000},
                          {1280,720,59940}, {1280,720,60000}, {1280,720,50000}};
    barrel_debug_set_modes(modes, 6, modes[2]);
    assert(!strcmp(barrel_native_caption(BrOutput), "1920 x 1080"));
    barrel_native_adjust(0, 1);
    barrel_native_adjust(1, -1);
    assert(barrel_cheat_mask() == 0 && !strcmp(barrel_native_caption(BrWingmen), "Off"));
    barrel_native_adjust(BrWingmen, 1);
    assert(barrel_cheat_mask() == (1u << BarrelWingmen));
    assert(!strcmp(barrel_native_caption(BrWingmen), "On"));
    barrel_native_adjust(BrWingmen, -1);
    assert(!barrel_cheat_mask() && !strcmp(barrel_native_caption(BrWingmen), "Off"));
    barrel_native_adjust(BrRender, 1);
    assert(!strcmp(barrel_native_caption(BrRender), "720p"));
    assert(barrel_render_height() == 720 && resize_events == 1);
    BarrelMode pending;
    barrel_native_adjust(BrOutput, 1);
    unsigned first = barrel_pending_output(&pending);
    assert(first && pending.height == 720 && pending.millihertz == 60000);
    BarrelMode earlier = pending;
    assert(!strcmp(barrel_native_caption(BrOutput), "1280 x 720"));
    barrel_native_adjust(BrRefresh, -1);
    assert(!strcmp(barrel_native_caption(BrRefresh), "59.940 Hz"));
    unsigned second = barrel_pending_output(&pending);
    assert(second && first != second && pending.millihertz == 59940);
    barrel_output_finished(first, earlier, 1);
    assert(barrel_pending_output(&pending) == second);
    barrel_output_finished(second, pending, 1);
    assert(!barrel_pending_output(&pending));
    barrel_native_adjust(BrOutput, 1);
    unsigned rejected = barrel_pending_output(&pending);
    barrel_output_finished(rejected, pending, 0);
    assert(!barrel_pending_output(&pending) && !strcmp(barrel_native_caption(BrOutput), "1280 x 720"));
    barrel_native_adjust(BrTarget, 1);
    assert(!strcmp(barrel_native_caption(BrTarget), "120 FPS"));
    barrel_native_adjust(BrTarget, 1);
    assert(!strcmp(barrel_native_caption(BrTarget), "30 FPS"));
    barrel_native_adjust(BrTarget, -1);
    barrel_debug_measured_fps(59500);
    assert(!strcmp(barrel_native_caption(BrTarget), "120 FPS / 60 live"));
    assert(barrel_debug_preference().target_fps == 60);
    barrel_debug_init();
    assert(barrel_debug_preference().target_fps == 120);
    assert(barrel_debug_preference().output.millihertz == 59940);
    assert(barrel_active_fps() == 120);
    assert(!barrel_shortcut_event(0) && !barrel_shortcut_event(1));
    char path[640], line[100];
    snprintf(path, sizeof path, "%s/debug-display.ini", root);
    FILE *fp = fopen(path, "w");
    assert(fp && fputs("v1 3840 2160 60000 2160 60\n", fp) >= 0 && fclose(fp) == 0);
    barrel_debug_init();
    BarrelDisplay migrated = barrel_debug_preference();
    assert(migrated.render_height == 1080 && migrated.output.width == 1920 && migrated.output.height == 1080);
    fp = fopen(path, "r");
    assert(fp && fgets(line, sizeof line, fp) && fclose(fp) == 0);
    assert(!strcmp(line, "v1 1920 1080 60000 1080 60\n"));
    puts("Native choices, wingman health, all frame targets and display persistence passed");
}
