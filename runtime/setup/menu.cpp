#include "backup.hpp"
#include "language_menu.hpp"
#include "boot_progress.h"
#include "ps5host.h"
#include "../graphics/sar_boot_ui.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

extern "C" int brps64_generate_module(const char *, const char *, const char *);
extern "C" int brps64_build_shaders(const char *, const char *);
extern "C" int barrel_link_game(const char *, const char *, int refresh, int fresh_main);
extern "C" int barrel_physics_pending(const char *);
extern "C" int barrel_module_complete(const char *, const char *);
extern "C" void ps5_pad_poll(void);
extern "C" int ps5_pad_sample_valid(void);
extern "C" uint32_t ps5_pad_buttons(void);

namespace {
using namespace barrel_setup;
constexpr char app_folder[] = "/app0";
enum class Screen { Language, Detect, Physics, Working, Error, OlderControls };
bool keep_old_controls = false, previous_build = false;
bool physics_update = false, fresh_main = false;
extern "C" int brps64_current_menu(const char *rows, uint64_t archive_size);
LanguageMenu languages;
SetupScreen status;
bool language_ready = false;
Screen screen = Screen::Detect;
Backup selected;
std::string root, message, current_file;
uint32_t previous;
int percentage = -1, step = 0;
std::string phase;
std::string active_module;
bool build_cancelled = false, launch_now = false, input_error = false, upgrading = false;
constexpr uint32_t circle = 0x2000, cross = 0x4000;

struct CancelHold {
    bool released = false, holding = false;
    uint64_t start = 0, last = 0;

    bool sample(bool valid, uint32_t buttons, uint64_t now) {
        if (!valid || now < last || now - last > 500) {
            released = holding = false;
        }
        last = now;
        if (!valid) return false;
        if (!(buttons & circle)) {
            released = true;
            holding = false;
        } else if (released && !holding) {
            start = now;
            holding = true;
        }
        return holding && now - start >= 2000;
    }
};
CancelHold cancel_hold;

bool poll_cancel() {
    ps5_pad_poll();
    previous = ps5_pad_buttons();
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    if (!build_cancelled && cancel_hold.sample(ps5_pad_sample_valid() != 0, previous,
            std::chrono::duration_cast<std::chrono::milliseconds>(now).count())) {
        host_log_sync("setup", "Build cancelled after a two-second Circle hold");
        build_cancelled = true;
    }
    return !build_cancelled;
}

void start_scan() {
    message.clear();
    screen = Screen::Detect;
    upgrading = input_error = build_cancelled = false;
    phase = "Checking the BRPS64 folder";
    current_file = "Looking for the game and update 2.0.0";
    step = 0;
    percentage = -1;
}

bool cpu_progress(const char *operation, uint64_t done, uint64_t total) {
    using Clock = std::chrono::steady_clock;
    static auto next = Clock::time_point{};
    static std::string last;
    auto now = Clock::now();
    std::string label = std::string(operation) + " - " + active_module;
    if (label == last && now < next) return !build_cancelled;
    last = label;
    next = now + std::chrono::milliseconds(120);
    current_file = label;
    percentage = sar_boot_ui::percent(done, total);
    sar_boot_tick();
    return poll_cancel();
}

using BuildClock = std::chrono::steady_clock;
void log_duration(const char *name, BuildClock::time_point start) {
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(BuildClock::now() - start);
    host_log_sync("setup", "Build timing %s: %lld ms", name, (long long)ms.count());
}

bool compile_modules() {
    fresh_main = false;
    step = 1;
    static constexpr const char *modules[] = {"rtld","subsdk3","subsdk0","subsdk1","sdk","subsdk2","main"};
    const std::string working = root + "/build-input/" + selected.fingerprint;
    for (size_t i = 0; i < sizeof(modules) / sizeof(modules[0]); ++i) {
        auto started = BuildClock::now();
        active_module = modules[i];
        phase = "Building CPU module " + std::to_string(i + 1) + " of 7";
        if (!cpu_progress("Reading module",0,1)) {
            message = "Build cancelled";
            return false;
        }
        const std::string output = working + "/cpu-" + active_module;
        if (mkdir(output.c_str(),0755) < 0 && errno != EEXIST) {
            message = "Cannot create CPU output folder";
            return false;
        }
        const std::string input = working + "/game/exefs/" + active_module;
        if (barrel_module_complete(working.c_str(), active_module.c_str())) {
            host_log_sync("setup","Using this backup's completed CPU stage: %s",active_module.c_str());
            continue;
        }
        int count = brps64_generate_module(input.c_str(),active_module.c_str(),output.c_str());
        log_duration(active_module.c_str(), started);
        if (count <= 0) {
            message = build_cancelled ? "Build cancelled" : "CPU build stopped at " + active_module;
            host_log_sync("setup","CPU build stopped at %s, result %d",active_module.c_str(),count);
            return false;
        }
        if (active_module == "main") fresh_main = true;
        host_log_sync("setup","CPU module %zu of 7 complete: %s (%d functions)",i + 1,
                      active_module.c_str(),count);
    }
    return true;
}

bool finish_build() {
    const std::string working = root + "/build-input/" + selected.fingerprint;
    step = 2;
    phase = "Preparing graphics shaders";
    active_module = "shader cache";
    if (!cpu_progress("Opening game assets",0,1)) { message = "Build cancelled"; return false; }
    auto stage_start = BuildClock::now();
    int stages = brps64_build_shaders((working+"/game").c_str(),(working+"/shader-cache").c_str());
    log_duration("Shaders", stage_start);
    if (stages < 0) {
        message = build_cancelled ? "Build cancelled" : "Shader preparation stopped";
        return false;
    }
    step = 3;
    phase = "Linking BRPS64";
    percentage = -1;
    current_file.clear();
    active_module = "game";
    stage_start = BuildClock::now();
    int result = barrel_link_game(working.c_str(), (working+"/guest.elf").c_str(), 0, fresh_main);
    log_duration("Link", stage_start);
    if (result != 0) {
        message = build_cancelled ? "Build cancelled" :
                  result == -5 ? "Cannot reserve memory for linking" :
                  result == -2 ? "Cannot read a compiled file" : "Final game link stopped";
        return false;
    }
    std::string value=selected.fingerprint+"\n", temporary=root+"/current-build.part";
    int fd=open(temporary.c_str(),O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW,0600);
    if (fd<0) { message="Cannot save build selection";return false; }
    size_t done=0;
    while (done<value.size()) {
        ssize_t bytes=write(fd,value.data()+done,value.size()-done);
        if (bytes<0 && errno==EINTR) continue;
        if (bytes<=0) break;
        done+=size_t(bytes);
    }
    bool ok=done==value.size() && fsync(fd)==0;
    if (close(fd)!=0) ok=false;
    if (!ok || rename(temporary.c_str(),(root+"/current-build").c_str())<0) {
        message="Cannot activate completed build";
        return false;
    }
    host_log_sync("setup","Build ready: %d shaders, game linked and activated",stages);
    return true;
}

void run() {
    phase = "Update 2.0.0  /  " + std::to_string(selected.files.size()) + " files";
    active_module.clear();
    build_cancelled = false;
    cancel_hold = {};
    screen = Screen::Working;
    percentage = 0;
    current_file.clear();
    using Clock = std::chrono::steady_clock;
    auto next = Clock::time_point{};
    auto update = [&](const std::string &file, uint64_t done, uint64_t total) {
        auto now = Clock::now();
        if (now < next)
            return true;
        next = now + std::chrono::milliseconds(110);
        current_file = file;
        percentage = sar_boot_ui::percent(done, total);
        sar_boot_tick();
        return poll_cancel();
    };
    const auto started = Clock::now();
    bool ok = prepare(selected, root, update, message, true);
    log_duration("File preparation", started);
    if (ok) {
        host_log_sync("setup", "Prepared %zu files and %llu bytes. Input index %s", selected.files.size(),
                      (unsigned long long)selected.bytes, selected.fingerprint.c_str());
        const auto cpu_start = Clock::now();
        ok = compile_modules();
        log_duration("CPU total", cpu_start);
        if (ok) ok = finish_build();
    } else {
        host_log_sync("setup", "File preparation stopped: %s", message.c_str());
    }
    selected = {};
    log_duration(ok ? "Ready" : "Stopped", started);
    if (ok) {
        launch_now = true;
    } else {
        screen = Screen::Error;
        host_log_sync("setup", "Build stopped: %s", message.c_str());
    }
}

void scan_and_build() {
    host_log_sync("setup", "Scanning the BRPS64 folder for the game and update 2.0.0");
    if (!discover(app_folder, SAR_INPUT_TITLE, SAR_INPUT_VERSION, selected, message)) {
        input_error = true;
        screen = Screen::Error;
        host_log_sync("setup", "Scan stopped: %s", message.c_str());
        return;
    }
    host_log_sync("setup", "Game and update 2.0.0 found in %s. Starting build: %zu files, index %s",
                  selected.inputs[1].path.empty() ? "one NUP" : "two NUPs",
                  selected.files.size(), selected.fingerprint.c_str());
    run();
}
} // namespace

extern "C" int barrel_setup_poll_input(void) {
    using Clock = std::chrono::steady_clock;
    static auto next = Clock::time_point{};
    const auto now = Clock::now();
    if (now >= next) {
        next = now + std::chrono::milliseconds(100);
        sar_boot_tick();
        return poll_cancel();
    }
    return !build_cancelled;
}

extern "C" int barrel_setup_cancelled(void) { return build_cancelled; }

extern "C" int barrel_setup_cpu_progress(const char *operation, unsigned long long done, unsigned long long total) {
    return cpu_progress(operation,done,total) ? 1 : 0;
}

extern "C" int barrel_setup_launch_requested(void) {
    bool requested=launch_now;
    launch_now=false;
    return requested ? 1 : 0;
}

extern "C" int32_t sceSystemServiceParamGetInt(int32_t, int32_t *);

extern "C" int barrel_setup_keep_old_controls(void) { return keep_old_controls; }

// Console builds include the native row handlers in their generated game.
// Older copies know rows 2-6 only. Reuse the cached modules once before
// mounting row 7. The linker publishes its output only after validation.
static int update_settings_controls(const std::string &build) {
    if (keep_old_controls || build == root) return 0;
    const auto rows = build + "/game/romfs_override/mission-rows.bin";
    auto link_start = std::chrono::steady_clock::now();
    if (brps64_current_menu(rows.c_str(), 0)) return 0;
    screen = Screen::Working;
    upgrading = true;
    phase = "Updating gameplay settings";
    active_module = "BRPS64";
    current_file = "Using saved modules";
    build_cancelled = false;
    cancel_hold = {};
    percentage = 0;
    sar_boot_progress(SAR_BOOT_START, 0, 0);
    sar_boot_progress(SAR_BOOT_SETUP, 0, 0);
    int result = barrel_link_game(build.c_str(), (build + "/guest.elf").c_str(), 0, 0);
    log_duration("Settings relink", link_start);
    if (result != 0) {
        host_log_sync("language", "Existing controls retained. Gameplay settings update incomplete");
        previous_build = true;
        screen = Screen::OlderControls;
        return 1;
    }
    sar_boot_progress(SAR_BOOT_START, 0, 0);
    return 0;
}

// An existing guest skips the normal translator. Refresh only the profiled
// batches in a separate resumable cache, then use the standard atomic linker.
static void refresh_physics() {
    const std::string base = host_build_root();
    const std::string output = base + "/cpu-physics-v1";
    const auto start = BuildClock::now();
    screen = Screen::Working;
    previous_build = build_cancelled = upgrading = false;
    cancel_hold = {};
    phase = "Updating collision physics";
    active_module = "Physics";
    current_file.clear();
    step = 1;
    percentage = 0;
    host_log_sync("setup", "BRPS64 " BRPS64_VERSION " starting");
    bool ok = mkdir(output.c_str(), 0755) == 0 || errno == EEXIST;
    if (ok) ok = brps64_generate_module((base + "/game/exefs/main").c_str(), "main", output.c_str()) > 0;
    if (ok) {
        phase = "Linking updated game";
        active_module = "BRPS64";
        step = 3;
        percentage = -1;
        ok = barrel_link_game(base.c_str(), (base + "/guest.elf").c_str(), 1, 0) == 0;
    }
    log_duration(ok ? "Physics update complete" : "Physics update stopped", start);
    if (ok) {
        physics_update = false;
        launch_now = true;
    } else {
        message = build_cancelled ? "Physics update paused" : "Physics update stopped";
        screen = Screen::Error;
    }
}

extern "C" int barrel_setup_begin(void) {
    root = host_data_root();
    // Re-entered after language selection or after the automatic build.
    previous = ps5_pad_buttons();
    if (!language_ready) {
        int32_t system_id = -1;
        if (sceSystemServiceParamGetInt(1, &system_id) < 0) system_id = -1;
        if (languages.needs_selection(root.c_str(), system_id)) {
            screen = Screen::Language;
            sar_boot_progress(SAR_BOOT_START, 0, 0);
            sar_boot_progress(SAR_BOOT_SETUP, 0, 0);
            return 1;
        }
        language_ready = true;
        host_log_sync("language", "BRPS64 " BRPS64_VERSION " saved=%s game=%s",
                      br_languages[br_language_choice()].code, br_game_language()->code);
    }
    int fd = open((std::string(host_build_root()) + "/guest.elf").c_str(), O_RDONLY | O_NOFOLLOW);
    if (fd >= 0) {
        close(fd);
        const std::string build = host_build_root();
        if (build != root && !keep_old_controls && barrel_physics_pending(build.c_str())) {
            screen = Screen::Physics;
            physics_update = true;
            phase = "Updating collision physics";
            current_file = "Preparing saved modules";
            step = 1;
            percentage = -1;
            sar_boot_progress(SAR_BOOT_START, 0, 0);
            sar_boot_progress(SAR_BOOT_SETUP, 0, 0);
            return 1;
        }
        return update_settings_controls(build);
    }
    if (errno != ENOENT) return 0;
    start_scan();
    sar_boot_progress(SAR_BOOT_START, 0, 0);
    sar_boot_progress(SAR_BOOT_SETUP, 0, 0);
    return 1;
}

extern "C" void barrel_setup_input(uint32_t buttons) {
    uint32_t pressed = buttons & ~previous;
    previous = buttons;
    if (screen == Screen::Physics || (physics_update && screen == Screen::Error && (pressed & cross))) {
        refresh_physics();
        return;
    }
    if (screen == Screen::Detect) {
        // Start on the first frame after setup has a display. No confirmation
        // or controller event is needed. A failed scan waits for an explicit retry.
        scan_and_build();
        return;
    }
    if (screen == Screen::Error || screen == Screen::OlderControls) {
        if (previous_build && (pressed & circle)) {
            keep_old_controls = true;
            launch_now = true;
        } else if (pressed & cross) {
            start_scan();
        }
        return;
    }
    if (screen == Screen::Language && languages.input(root.c_str(), buttons, pressed)) {
        language_ready = true;
        host_log_sync("language", "BRPS64 " BRPS64_VERSION " choice=%s game=%s",
                      br_languages[br_language_choice()].code, br_game_language()->code);
        launch_now = true;
    }
}

extern "C" const uint32_t *barrel_setup_draw(unsigned tick) {
    if (screen == Screen::Language) {
        status.release();
        return languages.draw();
    }
    if (screen == Screen::OlderControls)
        return status.notice(SetupScreen::Settings, "The settings update stopped", true);
    if (screen == Screen::Error) {
        const auto title = input_error ? SetupScreen::Files : build_cancelled ? SetupScreen::Paused : SetupScreen::Stopped;
        return status.notice(title, message, previous_build);
    }
    return status.progress(upgrading ? SetupScreen::Settings : SetupScreen::Setup,
                           step, percentage, phase, current_file, tick);
}

// Loading the cached build uses the same panel and CPU-side artwork as setup.
// The renderer copies each frame into its own submission buffer.
extern "C" const uint32_t *barrel_loading_draw(unsigned state, unsigned tick, uint64_t mib) {
    static constexpr const char *labels[] = {
        "Starting flight systems", "Reading game code", "Linking game code", "Indexing game files",
        "Loading game modules", "Linking modules", "Starting game engine", "Loading startup assets"};
    static constexpr int stages[] = {0,0,0,1,2,2,3,3};
    const unsigned index = state >> 8;
    if (index >= SAR_BOOT_ERROR)
        return status.notice(SetupScreen::Failed, "The game could not start", false);
    const int amount = int(state & 255);
    const std::string detail = index == SAR_BOOT_ASSETS && mib ? std::to_string(mib) + " MiB read" : "";
    return status.progress(SetupScreen::Load, stages[index], amount == 255 ? -1 : amount,
                           labels[index], detail, tick);
}

extern "C" void barrel_loading_release(void) { status.release(); }
