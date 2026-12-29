#include "debug_menu.h"
#include "game_language.h"
#include "ps5host.h"
#include "render_extent.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

const char *const barrel_debug_labels[BarrelCount] = {
#define CHEAT(id, label, hint, slot) label,
#include "cheats.def"
#undef CHEAT
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint requested, revision = 1, painted;
static atomic_int measured, active_fps = 60, active_height = 1080;
static atomic_uint pending_output;
static unsigned output_sequence;
static int language_save_error;
static BarrelMode confirmed_output;
extern void ipc_display_resolution_changed(void) __attribute__((weak));
/* Older compiled games import this callback. Their global shortcut is retired. */
int barrel_shortcut_event(unsigned event) { (void)event; return 0; }

int barrel_active_fps(void) { return atomic_load(&active_fps); }
int barrel_render_height(void) { return atomic_load(&active_height); }
static BarrelDisplay startup, selected;
static BarrelMode *modes;
static unsigned count;
static const int heights[] = {720, 1080};
static const int targets[] = {30, 60, 120};

static int same_size(BarrelMode a, BarrelMode b) { return a.width == b.width && a.height == b.height; }
static int same_mode(BarrelMode a, BarrelMode b) { return same_size(a, b) && a.millihertz == b.millihertz; }
static int mode_order(const void *a, const void *b) {
    const BarrelMode *x = a, *y = b;
    if (x->width != y->width) return x->width < y->width ? -1 : 1;
    if (x->height != y->height) return x->height < y->height ? -1 : 1;
    return (x->millihertz > y->millihertz) - (x->millihertz < y->millihertz);
}

static int persist(BarrelDisplay d);

void barrel_debug_init(void) {
    char path[640], line[128];
    int migrated = 0;
    BarrelDisplay d = {{1920, 1080, 60000}, sar_render_height(host_ini_int("render_height", 1080)), 60};
    snprintf(path, sizeof path, "%s/debug-display.ini", host_data_root());
    FILE *fp = fopen(path, "r");
    if (fp) {
        BarrelDisplay saved = {0};
        if (fgets(line, sizeof line, fp) &&
            sscanf(line, "v1 %u %u %u %d %d", &saved.output.width, &saved.output.height,
                   &saved.output.millihertz, &saved.render_height, &saved.target_fps) == 5 &&
            saved.output.width && saved.output.height && saved.output.millihertz &&
            saved.render_height > 0 &&
            (saved.target_fps == 30 || saved.target_fps == 60 || saved.target_fps == 120)) {
            d = saved;
            d.render_height = sar_render_height(saved.render_height);
            if (!sar_output_size_supported(d.output.width, d.output.height)) {
                d.output.width = 1920;
                d.output.height = 1080;
            }
            migrated = d.render_height != saved.render_height || !same_size(d.output, saved.output);
        }
        fclose(fp);
    }
    if (migrated && !persist(d)) host_log("menu", "Could not persist the migrated display settings");
    startup = selected = d;
    atomic_store(&active_height, d.render_height);
    atomic_store(&active_fps, d.target_fps);
}
BarrelDisplay barrel_debug_preference(void) { return startup; }
uint32_t barrel_cheat_mask(void) { return atomic_load(&requested); }
unsigned barrel_native_revision(void) { return atomic_load(&revision); }
void barrel_debug_measured_fps(int millifps) {
    int fps = millifps < 0 ? 0 : (millifps + 500) / 1000;
    if (fps > 999) fps = 999;
    if (atomic_exchange(&measured, fps) != fps) atomic_fetch_add(&revision, 1);
}
void barrel_native_painted(unsigned row) {
    if (row < BrRender || row >= BrRowCount) return;
    if (!(atomic_fetch_or(&painted, 1u << row) & (1u << row)))
        host_log("menu", "Native row %u bound to its game text component", row);
}
void barrel_mission_menu_event(unsigned event) {
    if (event == 0) host_log("menu", "Mission debug button available");
}
void barrel_debug_set_modes(const BarrelMode *available, unsigned total, BarrelMode active) {
    BarrelMode *copy = calloc((size_t)total + 1, sizeof(*copy));
    if (!copy) return;
    unsigned n = 0;
    for (unsigned i = 0; i < total; i++) {
        if (sar_output_size_supported(available[i].width, available[i].height) && available[i].millihertz) copy[n++] = available[i];
    }
    if (sar_output_size_supported(active.width, active.height) && active.millihertz) copy[n++] = active;
    qsort(copy, n, sizeof(*copy), mode_order);
    unsigned unique = 0;
    for (unsigned i = 0; i < n; i++)
        if (!unique || !same_mode(copy[i], copy[unique-1])) copy[unique++] = copy[i];
    pthread_mutex_lock(&lock);
    free(modes);
    modes = copy;
    count = unique;
    selected.output = confirmed_output = active;
    atomic_store(&pending_output, 0);
    atomic_fetch_add(&revision, 1);
    pthread_mutex_unlock(&lock);
    host_log("menu", "Display reports %u distinct output modes, active %ux%u at %u mHz",
             unique, active.width, active.height, active.millihertz);
}

static int persist(BarrelDisplay d) {
    if (!d.output.width) return 0;
    char path[640], temp[650];
    snprintf(path, sizeof path, "%s/debug-display.ini", host_data_root());
    snprintf(temp, sizeof temp, "%s.tmp", path);
    FILE *fp = fopen(temp, "w");
    if (!fp) return 0;
    int ok = fprintf(fp, "v1 %u %u %u %d %d\n", d.output.width, d.output.height,
                     d.output.millihertz, d.render_height, d.target_fps) > 0 &&
             fflush(fp) == 0 && fsync(fileno(fp)) == 0;
    if (fclose(fp) != 0) ok = 0;
    if (ok && rename(temp, path) == 0) return 1;
    remove(temp);
    return 0;
}

unsigned barrel_pending_output(BarrelMode *mode) {
    if (!atomic_load(&pending_output)) return 0;
    pthread_mutex_lock(&lock);
    unsigned request = atomic_load(&pending_output);
    if (request) *mode = selected.output;
    pthread_mutex_unlock(&lock);
    return request;
}

void barrel_output_finished(unsigned sequence, BarrelMode mode, int success) {
    pthread_mutex_lock(&lock);
    if (success) confirmed_output = mode;
    if (sequence == output_sequence || same_mode(selected.output, confirmed_output)) {
        selected.output = confirmed_output;
        atomic_store(&pending_output, 0);
    }
    BarrelDisplay applied = selected;
    applied.output = confirmed_output;
    if (success && !persist(applied)) host_log("menu", "Could not save the active TV mode");
    atomic_fetch_add(&revision, 1);
    pthread_mutex_unlock(&lock);
}

static BarrelMode next_mode(BarrelMode old, int resize, int direction) {
    if (!count) return old;
    unsigned pos = 0;
    while (pos < count && !same_mode(modes[pos], old)) pos++;
    if (pos == count) pos = 0;
    for (unsigned step = 0; step < count; step++) {
        pos = direction > 0 ? (pos+1) % count : (pos+count-1) % count;
        if (!resize && same_size(modes[pos], old)) return modes[pos];
        if (resize && !same_size(modes[pos], old)) {
            BarrelMode chosen = modes[pos];
            uint32_t best = UINT32_MAX;
            for (unsigned i = 0; i < count; i++) {
                if (!same_size(modes[i], modes[pos])) continue;
                uint32_t hz = modes[i].millihertz;
                uint32_t diff = hz > old.millihertz ? hz-old.millihertz : old.millihertz-hz;
                if (diff < best) { best = diff; chosen = modes[i]; }
            }
            return chosen;
        }
    }
    return old;
}
static int cycle(int current, const int *choices, int n, int direction) {
    for (int i = 0; i < n; i++)
        if (current == choices[i]) return choices[(i + n + direction) % n];
    return choices[0];
}
void barrel_native_adjust(unsigned row, int direction) {
    if (row < BrRender || row >= BrRowCount || (direction != -1 && direction != 1)) return;
    if (row == BrLanguageRow) {
        pthread_mutex_lock(&lock);
        int next = ((int)br_language_choice() + BR_LANG_COUNT + direction) % BR_LANG_COUNT;
        language_save_error = !br_language_save_next(host_data_root(), (unsigned)next);
        if (language_save_error)
            host_log("language", "Could not save the new language. Keeping %s", br_languages[br_language_choice()].code);
        else
            host_log("language", "Next launch %s, current game %s", br_languages[next].code, br_game_language()->code);
        pthread_mutex_unlock(&lock);
    } else if (row == BrWingmen) {
        atomic_fetch_xor(&requested, 1u << BarrelWingmen);
    } else {
        pthread_mutex_lock(&lock);
        BarrelDisplay d = selected;
        if (row == BrRender) d.render_height = cycle(d.render_height, heights, sizeof heights / sizeof heights[0], direction);
        if (row == BrTarget) d.target_fps = cycle(d.target_fps, targets, 3, direction);
        int resized = 0;
        if (row == BrOutput || row == BrRefresh) {
            d.output = next_mode(d.output, row == BrOutput, direction);
            if (!same_mode(d.output, selected.output)) {
                selected.output = d.output;
                if (++output_sequence == 0) ++output_sequence;
                atomic_store(&pending_output, output_sequence);
            }
        } else {
            BarrelDisplay applied = d;
            applied.output = confirmed_output;
            if (persist(applied)) {
                selected = d;
                if (row == BrTarget) {
                    atomic_store(&active_fps, d.target_fps);
                    host_log("menu", "Live frame target %d fps", d.target_fps);
                } else {
                    atomic_store(&active_height, d.render_height);
                    resized = 1;
                    host_log("menu", "Virtual display changed to %dp", d.render_height);
                }
            } else host_log("menu", "Could not save the new display setting");
        }
        pthread_mutex_unlock(&lock);
        if (resized && ipc_display_resolution_changed) ipc_display_resolution_changed();
    }
    atomic_fetch_add(&revision, 1);
}

// Native text widgets may keep a string after the event that supplied it.
typedef struct Caption { struct Caption *next; char text[64]; } Caption;
static Caption *captions;
const char *barrel_native_caption(unsigned row) {
    if (row < BrRender || row >= BrRowCount) return "";
    if (row == BrWingmen)
        return (barrel_cheat_mask() & (1u << BarrelWingmen)) ? "On" : "Off";
    if (row == BrLanguageRow) {
        pthread_mutex_lock(&lock);
        const char *value = language_save_error ? "Save failed" : br_languages[br_language_choice()].label;
        pthread_mutex_unlock(&lock);
        return value;
    }
    char text[64] = "";
    pthread_mutex_lock(&lock);
    const BarrelMode mode = selected.output;
    if (row == BrRender) snprintf(text, sizeof text, "%dp", selected.render_height);
    else if (row == BrOutput && mode.width) {
        if (sar_output_size_supported(mode.width, mode.height)) snprintf(text, sizeof text, "%u x %u", mode.width, mode.height);
        else snprintf(text, sizeof text, "System");
    }
    else if (row == BrRefresh && mode.millihertz) {
        if (mode.millihertz % 1000) snprintf(text, sizeof text, "%.3f Hz", mode.millihertz / 1000.0);
        else snprintf(text, sizeof text, "%u Hz", mode.millihertz / 1000);
    } else if (row == BrTarget) {
        int fps = atomic_load(&measured);
        if (fps) snprintf(text, sizeof text, "%d FPS / %d live", selected.target_fps, fps);
        else snprintf(text, sizeof text, "%d FPS", selected.target_fps);
    } else snprintf(text, sizeof text, "Detecting");
    Caption *label = captions;
    while (label && strcmp(label->text, text)) label = label->next;
    if (!label) {
        label = malloc(sizeof *label);
        if (label) {
            strcpy(label->text, text);
            label->next = captions;
            captions = label;
        }
    }
    pthread_mutex_unlock(&lock);
    return label ? label->text : "";
}
