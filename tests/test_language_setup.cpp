// Exercise the actual startup screens with no game data or PS5 service.
#define SAR_INPUT_TITLE 0
#define SAR_INPUT_VERSION 0
#define BRPS64_VERSION "test"
#include "../runtime/setup/menu.cpp"
#include <cassert>
#include <fstream>

static std::string data_dir, build_dir;
static int revision = 2, link_result, linked, scans, prepared;
static bool found = false;
namespace barrel_setup {
bool discover(const std::string &dir, uint64_t, uint32_t, Backup &backup, std::string &error) {
    assert(dir == "/app0");
    ++scans;
    if (!found) {
        error = "No compatible game found";
        return false;
    }
    backup.fingerprint.assign(64, 'A');
    backup.files.emplace_back();
    return true;
}
bool prepare(const Backup &backup, const std::string &root, const Progress &report, std::string &, bool direct) {
    ++prepared;
    assert(direct && root == data_dir && screen == Screen::Working);
    assert(!mkdir((root + "/build-input").c_str(), 0700));
    build_dir = root + "/build-input/" + backup.fingerprint;
    assert(!mkdir(build_dir.c_str(), 0700));
    assert(report("romfs/data.zip", 1, 2));
    assert(percentage == 50 && barrel_setup_draw(0));
    return true;
}
}
extern "C" const char *host_data_root() { return data_dir.c_str(); }
extern "C" const char *host_build_root() { return build_dir.c_str(); }
extern "C" void host_log(const char *, const char *, ...) {}
extern "C" void host_log_sync(const char *, const char *, ...) {}
extern "C" void ps5_pad_poll() {}
extern "C" int ps5_pad_sample_valid() { return 1; }
extern "C" uint32_t ps5_pad_buttons() { return 0; }
extern "C" int32_t sceSystemServiceParamGetInt(int32_t param, int32_t *value) {
    assert(param == 1); *value = 9; return 0;
}
extern "C" int brps64_generate_module(const char *, const char *, const char *) { std::abort(); }
extern "C" int brps64_build_shaders(const char *, const char *) { assert(step == 2); return 2; }
extern "C" int barrel_module_complete(const char *, const char *) { assert(step == 1); return 1; }
extern "C" int brps64_current_menu(const char *file, uint64_t size) {
    assert(file == build_dir + "/game/romfs_override/mission-rows.bin" && size == 0);
    return revision == 2 || revision == 3;
}
extern "C" int barrel_physics_pending(const char *dir) {
    assert(build_dir == dir);
    return 0;  // Test 14 already completed the physics update.
}
extern "C" int barrel_link_game(const char *dir, const char *dest, int refresh, int fresh) {
    assert(!refresh && !fresh);  // Fixture reuses the cached main module.
    assert(build_dir == dir && dest == build_dir + "/guest.elf");
    if (!upgrading) {
        assert(step == 3);
        std::ofstream(dest) << "fixture";
    } else ++linked;
    return link_result;
}
int main(int argc, char **argv) {
    assert(argc == 2);
    data_dir = build_dir = argv[1];
    assert(barrel_setup_begin() && screen == Screen::Language);
    assert(barrel_setup_draw(0));
    barrel_setup_input(cross);
    assert(!barrel_setup_launch_requested());
    barrel_setup_input(0);
    barrel_setup_input(0x40); // D-pad down
    barrel_setup_input(cross);
    assert(barrel_setup_launch_requested());
    assert(!strcmp(br_game_language()->code,"ja"));
    assert(barrel_setup_begin() && screen == Screen::Detect);
    assert(barrel_setup_draw(0));
    barrel_setup_input(0); // No confirmation, even without any buttons pressed.
    assert(screen == Screen::Error && scans == 1 && !prepared && barrel_setup_draw(0));
    barrel_setup_input(0);
    assert(scans == 1);
    barrel_setup_input(cross);
    assert(screen == Screen::Detect);
    barrel_setup_input(circle);
    assert(screen == Screen::Error && !build_cancelled && scans == 2 && barrel_setup_draw(0));
    CancelHold h;
    for (unsigned i=0; i<30; ++i) assert(!h.sample(true, circle, i*100));
    assert(!h.sample(true, 0, 3000));
    assert(!h.sample(true, circle, 3100));
    assert(!h.sample(false, circle, 3200));
    for (unsigned i=0; i<30; ++i) assert(!h.sample(true, circle, 3300+i*100));
    assert(!h.sample(true, 0, 6300));
    assert(!h.sample(true, circle, 6400));
    assert(!h.sample(true, circle, 9800));
    assert(!h.sample(true, 0, 9900));
    for (unsigned i=0; i<20; ++i) assert(!h.sample(true, circle, 10000+i*100));
    assert(h.sample(true, circle, 12000));
    found = true;
    barrel_setup_input(cross);
    barrel_setup_input(0);
    assert(scans == 3 && prepared == 1 && barrel_setup_launch_requested());
    assert(!barrel_setup_launch_requested());
    std::string key;
    std::ifstream(data_dir + "/current-build") >> key;
    assert(key == std::string(64,'A'));
    assert(!barrel_setup_begin() && scans == 3);
    for (int phase=0; phase<=SAR_BOOT_ERROR; ++phase)
        assert(barrel_loading_draw((phase<<8) | 255, 7, 123));
    barrel_loading_release();
    assert(br_language_save_next(data_dir.c_str(), 5));
    language_ready = false;
    assert(!barrel_setup_begin() && linked == 0 && !strcmp(br_game_language()->code,"fr-CA"));
    revision = 1;
    assert(!barrel_setup_begin() && linked == 1);
    revision = 2;
    assert(!barrel_setup_begin() && linked == 1);
    revision = 3;
    assert(!barrel_setup_begin() && linked == 1);
    revision = 1;
    link_result = -1;
    assert(barrel_setup_begin() && screen == Screen::OlderControls && linked == 2);
    assert(barrel_setup_draw(0));
    found = false;
    barrel_setup_input(cross);
    barrel_setup_input(0);
    assert(screen == Screen::Error && prepared == 1 && barrel_setup_draw(0));
    barrel_setup_input(circle);
    assert(barrel_setup_launch_requested() && barrel_setup_keep_old_controls());
    assert(!barrel_setup_begin() && linked == 2);
}
