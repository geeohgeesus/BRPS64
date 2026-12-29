#pragma once
#include <algorithm>
#include <string>
#include <vector>

namespace barrel_setup {
// The first-install objects and their registration tables stay intact.
// Substitute by basename, keeping the established linker order.
template<class Object>
bool use_physics_objects(std::vector<Object> &main, const std::vector<Object> &changes) {
    if (main.size() != 8029 || changes.size() != 256) return false;
    size_t cursor = 0;
    for (const auto &item : changes) {
        const std::string name = item.path.substr(item.path.rfind('/') + 1);
        if (name.size() != sizeof("main_00000_0000.cpp.o") - 1 ||
            name.compare(0, 5, "main_") || name.find_first_not_of("0123456789", 5) != 10 ||
            name.compare(10, std::string::npos, "_0000.cpp.o") || item.bytes < 64) return false;
        while (cursor < main.size()) {
            const auto &old = main[cursor].path;
            if (old.compare(old.rfind('/') + 1, std::string::npos, name) >= 0) break;
            ++cursor;
        }
        if (cursor == main.size()) return false;
        const auto &old = main[cursor].path;
        if (old.compare(old.rfind('/') + 1, std::string::npos, name)) return false;
        main[cursor++] = item;
    }
    return true;
}
} // namespace barrel_setup
