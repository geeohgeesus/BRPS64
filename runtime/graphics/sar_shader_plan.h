#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <set>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace sar {
// Only local stage IDs with complete files in this build can enter the plan.
inline bool stage_id(const std::string& id) {
    return id.size() == 16 && id.find_first_not_of("0123456789abcdef") == std::string::npos;
}
inline std::vector<std::string> shader_plan(const std::string& dir, const std::string& log) {
    constexpr size_t limit = 320;
    std::vector<std::string> plan;
    std::set<std::string> seen;
    auto add = [&](const std::string& id) {
        if (plan.size() >= limit || !stage_id(id) || !seen.insert(id).second) return;
        struct stat st{};
        if (!stat((dir+id+".spv").c_str(), &st) && S_ISREG(st.st_mode) &&
            st.st_size >= 20 && st.st_size <= 16*1024*1024 && st.st_size % 4 == 0 &&
            !stat((dir+id+".meta").c_str(), &st) && S_ISREG(st.st_mode) && st.st_size > 0)
            plan.push_back(id);
    };
    // A previous run gives a much better order than size alone. Limit startup
    // work even if a user has accumulated many sessions in the log.
    if (FILE *fp = std::fopen(log.c_str(),"rb")) {
        std::fseek(fp,0,SEEK_END);
        long end = std::ftell(fp);
        std::fseek(fp,std::max(0L,end-8L*1024*1024),SEEK_SET);
        char line[512];
        while (plan.size()<limit && std::ftell(fp)<end && std::fgets(line,sizeof line,fp)) {
            const char *p = std::strstr(line,"[vk] fragment shader ");
            if (!p) continue;
            char id[17]{};
            unsigned ms = 0;
            if (std::sscanf(p,"[vk] fragment shader %16[0-9a-f] prepared at first use in %u ms",id,&ms)==2 && ms>=50)
                add(id);
        }
        std::fclose(fp);
    }
    // Also cover later missions and first installs with no timing history.
    std::vector<std::pair<long long,std::string>> large;
    if (DIR *d = opendir(dir.c_str())) {
        while (const auto *e = readdir(d)) {
            const std::string file(e->d_name);
            if (file.size()!=20 || file.compare(16,4,".spv") || !stage_id(file.substr(0,16))) continue;
            struct stat st{};
            if (!stat((dir+file).c_str(),&st) && st.st_size>=384*1024 && st.st_size<=16*1024*1024)
                large.emplace_back(-static_cast<long long>(st.st_size),file.substr(0,16));
        }
        closedir(d);
    }
    std::sort(large.begin(),large.end());
    for (const auto& item : large) add(item.second);
    return plan;
}
} // namespace sar
