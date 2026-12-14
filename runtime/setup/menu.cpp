#include "backup.hpp"
#include "boot_progress.h"
#include "ps5host.h"
#include "../graphics/sar_boot_ui.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

extern "C" int brps64_generate_module(const char *, const char *, const char *);
extern "C" int brps64_build_shaders(const char *, const char *);
extern "C" int barrel_link_game(const char *, const char *);
extern "C" int barrel_module_complete(const char *, const char *);
extern "C" void ps5_pad_poll(void);
extern "C" uint32_t ps5_pad_buttons(void);

namespace {
using namespace barrel_setup;
constexpr char app_folder[] = "/app0";
enum class Screen { Browse, Review, Working, Done, Error };
struct Entry {
    std::string name, path;
    bool directory;
};
struct Folder {
    std::string name, path;
    size_t cursor = 0;
};

Screen screen = Screen::Browse;
std::vector<Folder> folders;
std::vector<Entry> entries;
Backup selected;
std::string root, message, current_file;
size_t cursor;
uint32_t previous;
int percentage;
std::string phase = "Preparing game files";
std::string active_module;
bool build_cancelled = false;
bool launch_now = false;

std::string upper(std::string s) {
    for (char &c : s)
        c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}
bool is_dir(const std::string &path) {
    int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0) return false;
    close(fd);
    return true;
}
void refresh(size_t at = 0) {
    entries.clear();
    screen = Screen::Browse;
    if (folders.empty()) {
        entries.push_back({"BRPS64 folder", app_folder, true});
        entries.push_back({"Internal backups", root + "/backups", true});
        for (int i = 0; i < 8; ++i) {
            std::string path = "/mnt/usb" + std::to_string(i);
            if (is_dir(path))
                entries.push_back({"USB " + std::to_string(i), path, true});
        }
    } else {
        const std::string &path = folders.back().path;
        const bool in_app_folder = path == app_folder;
        DIR *d = opendir(path.c_str());
        if (!d) {
            screen = Screen::Error;
            message = "Cannot open this folder";
            return;
        }
        size_t seen = 0, unknown = 0;
        int metadata_error = 0;
        while (dirent *e = readdir(d)) {
            ++seen;
            std::string name = e->d_name;
            if (name.empty() || name[0] == '.') continue;
            const bool backup = name.size() >= 4 && upper(name.substr(name.size() - 4)) == ".NUP";
            if (in_app_folder && !backup) continue;
            std::string child = path + "/" + name;
            unsigned type = e->d_type;
            if (type == DT_UNKNOWN) {
                if (is_dir(child)) {
                    type = DT_DIR;
                } else if (backup) {
                    int fd = open(child.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
                    if (fd >= 0) {
                        if (lseek(fd, 0, SEEK_END) >= 0) type = DT_REG;
                        close(fd);
                    }
                }
                if (type == DT_UNKNOWN) {
                    metadata_error = errno;
                    ++unknown;
                    continue;
                }
            }
            if ((type == DT_DIR && !in_app_folder) || (type == DT_REG && backup))
                entries.push_back({name, child, type == DT_DIR});
        }
        closedir(d);
        host_log("setup", "Backup folder: %zu directory entries, %zu choices, %zu unknown, last error %d",
                 seen, entries.size(), unknown, metadata_error);
        std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) {
            if (a.directory != b.directory)
                return a.directory;
            return a.name < b.name;
        });
    }
    cursor = entries.empty() ? 0 : std::min(at, entries.size() - 1);
}
void back() {
    if (screen != Screen::Browse) {
        refresh(cursor);
        return;
    }
    if (folders.empty())
        return;
    size_t at = folders.back().cursor;
    folders.pop_back();
    refresh(at);
}
constexpr uint32_t up = 0x10, down = 0x40, circle = 0x2000, cross = 0x4000, triangle = 0x1000;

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
    ps5_pad_poll();
    uint32_t buttons = ps5_pad_buttons();
    if ((buttons & ~previous & circle) != 0) build_cancelled = true;
    previous = buttons;
    return !build_cancelled;
}

bool compile_modules() {
    static constexpr const char *modules[] = {"rtld","subsdk3","subsdk0","subsdk1","sdk","subsdk2","main"};
    const std::string working = root + "/build-input/" + selected.fingerprint;
    for (size_t i = 0; i < sizeof(modules) / sizeof(modules[0]); ++i) {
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
        if (count <= 0) {
            message = build_cancelled ? "Build cancelled" : "CPU build stopped at " + active_module;
            host_log_sync("setup","CPU build stopped at %s, result %d",active_module.c_str(),count);
            return false;
        }
        host_log_sync("setup","CPU module %zu of 7 complete: %s (%d functions)",i + 1,
                      active_module.c_str(),count);
    }
    return true;
}

bool finish_build() {
    const std::string working = root + "/build-input/" + selected.fingerprint;
    phase = "Building graphics shaders";
    active_module = "shader cache";
    if (!cpu_progress("Opening game assets",0,1)) { message = "Build cancelled"; return false; }
    int stages = brps64_build_shaders((working+"/game").c_str(),(working+"/shader-cache").c_str());
    if (stages < 0) {
        message = build_cancelled ? "Build cancelled" : "Shader preparation stopped";
        return false;
    }
    phase = "Linking Barrel Roll";
    active_module = "game";
    if (barrel_link_game(working.c_str(),(working+"/guest.elf").c_str()) != 0) {
        message = build_cancelled ? "Build cancelled" : "Final game link stopped";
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
    host_log_sync("setup","Build ready from selected backup: %d shaders, game linked and activated",stages);
    return true;
}

void run() {
    phase = "Preparing game files";
    active_module.clear();
    build_cancelled = false;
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
        ps5_pad_poll();
        uint32_t buttons = ps5_pad_buttons();
        bool cancel = (buttons & ~previous & circle) != 0;
        previous = buttons;
        return !cancel;
    };
    bool ok = prepare(selected, root, update, message, true);
    if (ok) {
        host_log_sync("setup", "Prepared %zu files and %llu bytes. Input index %s", selected.files.size(),
                      (unsigned long long)selected.bytes, selected.fingerprint.c_str());
        ok = compile_modules() && finish_build();
    } else {
        host_log_sync("setup", "File preparation stopped: %s", message.c_str());
    }
    screen = ok ? Screen::Done : Screen::Error;
}
void choose() {
    if (screen == Screen::Done) { launch_now = true; return; }
    if (screen == Screen::Review) {
        run();
        return;
    }
    if (screen != Screen::Browse) {
        back();
        return;
    }
    if (entries.empty())
        return;
    Entry entry = entries[cursor];
    if (entry.directory) {
        folders.push_back({entry.name, entry.path, cursor});
        refresh();
        return;
    }
    if (inspect(entry.path, SAR_INPUT_TITLE, SAR_INPUT_VERSION, selected, message)) {
        screen = Screen::Review;
        host_log_sync("setup", "Backup recognized: %zu files, %llu bytes; index %s", selected.files.size(),
                      (unsigned long long)selected.bytes, selected.fingerprint.c_str());
    } else
        screen = Screen::Error;
}
std::string fit(std::string s, size_t n) {
    if (s.size() > n) {
        size_t first = n / 2;
        s = s.substr(0, first) + "..." + s.substr(s.size() - (n - first - 3));
    }
    return upper(s);
}
} // namespace

extern "C" int barrel_setup_poll_input(void) {
    using Clock = std::chrono::steady_clock;
    static auto next = Clock::time_point{};
    const auto now = Clock::now();
    if (now >= next) {
        next = now + std::chrono::milliseconds(100);
        sar_boot_tick();
        ps5_pad_poll();
        const uint32_t buttons = ps5_pad_buttons();
        if ((buttons & ~previous & circle) != 0) build_cancelled = true;
        previous = buttons;
    }
    return !build_cancelled;
}

extern "C" int barrel_setup_cpu_progress(const char *operation, unsigned long long done, unsigned long long total) {
    return cpu_progress(operation,done,total) ? 1 : 0;
}

extern "C" int barrel_setup_launch_requested(void) {
    bool requested=launch_now;
    launch_now=false;
    return requested ? 1 : 0;
}

extern "C" int barrel_setup_begin(void) {
    root = host_data_root();
    int fd = open((std::string(host_build_root()) + "/guest.elf").c_str(), O_RDONLY | O_NOFOLLOW);
    if (fd >= 0) { close(fd); return 0; }
    if (errno != ENOENT) return 0;
    mkdir((root + "/backups").c_str(), 0755);
    refresh();
    host_log_sync("setup", "First run. Select a backup from the BRPS64 folder, internal backups or USB.");
    sar_boot_progress(SAR_BOOT_START, 0, 0);
    sar_boot_progress(SAR_BOOT_SETUP, 0, 0);
    return 1;
}

extern "C" void barrel_setup_input(uint32_t buttons) {
    uint32_t pressed = buttons & ~previous;
    previous = buttons;
    if (pressed & circle)
        back();
    else if (pressed & cross)
        choose();
    else if (screen == Screen::Browse) {
        if ((pressed & up) && cursor)
            --cursor;
        else if ((pressed & down) && cursor + 1 < entries.size())
            ++cursor;
        else if (pressed & triangle)
            refresh(cursor);
    }
}

extern "C" void barrel_setup_draw(void *surface) {
    using namespace sar_boot_ui;
    auto &c = *static_cast<Canvas *>(surface);
    backdrop(c);
    shade(c, 179, 211);
    c.bar(32, 180, 576, 1, dim);
    auto line = [&](int y, const std::string &s, Color col = paper) { c.text(32, y, fit(s, 47).c_str(), 2, col); };
    auto hint = [&](const std::string &s) { c.text(32, 333, fit(s, 94).c_str(), 1, pale); };
    switch (screen) {
    case Screen::Browse: {
        line(192, folders.empty() ? "Select backup location" : folders.back().name);
        if (entries.empty()) {
            line(228, "No NUP backups here", pale);
            if (folders.size() == 1) {
                const std::string hint = folders.back().path == app_folder
                    ? "Place your .nup beside eboot.bin, then press Triangle" : folders.back().path;
                c.text(32, 260, fit(hint, 92).c_str(), 1, pale);
            }
        }
        size_t top = cursor > 3 ? cursor - 3 : 0;
        for (size_t i = top; i < entries.size() && i < top + 4; ++i) {
            int y = 220 + int(i - top) * 23;
            if (i == cursor)
                c.bar(32, y - 4, 576, 22, dim);
            std::string name = entries[i].name + (entries[i].directory && !folders.empty() ? "/" : "");
            c.text(40, y, fit(name, 46).c_str(), 2, i == cursor ? mint : pale);
        }
        hint("D-PAD  CHOOSE       X  OPEN       CIRCLE  BACK       TRIANGLE  REFRESH");
        break;
    }
    case Screen::Review: {
        line(192, "Backup ready", mint);
        line(225, selected.path.substr(selected.path.find_last_of('/') + 1));
        char info[80];
        std::snprintf(info, sizeof info, "UPDATE 2.0.0   %zu FILES   %.1f GIB", selected.files.size(),
                      double(selected.bytes) / (1ull << 30));
        line(259, info, pale);
        const bool direct = std::any_of(selected.files.begin(), selected.files.end(), [](const barrel_setup::File &f) {
            return f.path == "romfs/data.zip" && !f.compressed;
        });
        hint(direct ? "X  START BUILD       KEEP THE BACKUP CONNECTED       CIRCLE  BACK"
                    : "X  START BUILD       CIRCLE  BACK");
        break;
    }
    case Screen::Working:
        line(192, phase);
        line(228, current_file, pale);
        line(267, std::to_string(percentage) + "%", mint);
        flight_progress(c, 32, 608, 296, percentage, 0);
        hint("CIRCLE  CANCEL");
        break;
    case Screen::Done:
        line(192, "Build complete", mint);
        line(232, "Barrel Roll is ready to play");
        hint("X  START GAME");
        break;
    case Screen::Error:
        line(192, "Setup stopped");
        line(232, message, pale);
        hint("CIRCLE  BACK");
        break;
    }
}
