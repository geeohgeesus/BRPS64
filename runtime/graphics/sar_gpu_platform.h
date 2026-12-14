// POSIX platform adaptation of SpaceAnimalsRecomp os/plat_linux.h (GPL-3.0).
#pragma once
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <pthread.h>
#include <sched.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <dirent.h>
#ifndef MAX_PATH
#define MAX_PATH 4096
#endif
#ifndef INFINITE
#define INFINITE 0xFFFFFFFFu
#endif

// ---------------------------------------------------------------- temps
typedef union {
    struct {
        uint32_t LowPart;
        int32_t HighPart;
    };
    int64_t QuadPart;
} LARGE_INTEGER;

inline uint64_t plat_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
inline uint64_t GetTickCount64() { return plat_ns() / 1000000ull; }
inline int QueryPerformanceCounter(LARGE_INTEGER* t) {
    t->QuadPart = (int64_t)plat_ns();
    return 1;
}
inline int QueryPerformanceFrequency(LARGE_INTEGER* f) {
    f->QuadPart = 1000000000ll;
    return 1;
}
// Sommeil précis (CLOCK_MONOTONIC absolu : pas de dérive si un signal interrompt l'attente)
inline void plat_sleep_ns(int64_t ns) {
    if (ns <= 0) return;
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t fin = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec + (uint64_t)ns;
    ts.tv_sec = (time_t)(fin / 1000000000ull);
    ts.tv_nsec = (long)(fin % 1000000000ull);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {}
}
inline void Sleep(uint32_t ms) {
    if (ms == INFINITE)
        for (;;) pause();
    if (!ms) {
        sched_yield();
        return;
    }
    plat_sleep_ns((int64_t)ms * 1000000ll);
}
inline int SwitchToThread() { return sched_yield() == 0; }
#define YieldProcessor() __builtin_ia32_pause()

typedef pthread_rwlock_t SRWLOCK;
#define SRWLOCK_INIT PTHREAD_RWLOCK_INITIALIZER
inline void AcquireSRWLockShared(SRWLOCK* l) { pthread_rwlock_rdlock(l); }
inline void ReleaseSRWLockShared(SRWLOCK* l) { pthread_rwlock_unlock(l); }
inline void AcquireSRWLockExclusive(SRWLOCK* l) { pthread_rwlock_wrlock(l); }
inline void ReleaseSRWLockExclusive(SRWLOCK* l) { pthread_rwlock_unlock(l); }
inline bool TryAcquireSRWLockExclusive(SRWLOCK* l) { return pthread_rwlock_trywrlock(l) == 0; }

// ---------------------------------------------------------------- mémoire, chaînes, fichiers
inline int _stricmp(const char* a, const char* b) { return strcasecmp(a, b); }
inline int _strnicmp(const char* a, const char* b, size_t n) { return strncasecmp(a, b, n); }
inline int _putenv_s(const char* n, const char* v) { return setenv(n, v, 1); }
inline int _mkdir(const char* p) { return mkdir(p, 0755); }
inline int _access(const char* p, int m) { return access(p, m); }
#define _fseeki64 fseeko
#define _ftelli64 ftello
inline int localtime_s(struct tm* r, const time_t* t) { return localtime_r(t, r) ? 0 : errno; }
inline int gmtime_s(struct tm* r, const time_t* t) { return gmtime_r(t, r) ? 0 : errno; }
#define _mkgmtime timegm
inline unsigned long GetCurrentProcessId() { return (unsigned long)getpid(); }

// Dossier de l'exécutable, avec le séparateur final (équivalent de GetModuleFileName + coupe au dernier « \ »)
inline unsigned long GetLastError() { return (unsigned long)errno; }

// ---------------------------------------------------------------- types et fichiers (équivalents des appels Win32 du runtime)
typedef unsigned long DWORD;   // (les journaux l'écrivent en %lu / %lx, comme sous Windows ; valeurs sur 32 bits)
typedef int BOOL;
typedef unsigned int UINT;
typedef unsigned long long ULONGLONG;
typedef void* HANDLE;
typedef void* HMODULE;
#ifndef INVALID_HANDLE_VALUE
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#endif
#define INVALID_FILE_ATTRIBUTES 0xFFFFFFFFu
#define FILE_ATTRIBUTE_DIRECTORY 0x10u
#define FILE_ATTRIBUTE_NORMAL 0x80u
#define MOVEFILE_REPLACE_EXISTING 0x1u
struct FILETIME {
    DWORD dwLowDateTime, dwHighDateTime;
};
// date en unités de 100 ns depuis 1601, comme Windows (seul l'ordre et l'égalité servent au runtime)
inline FILETIME plat_filetime(const struct timespec& t) {
    const uint64_t v = ((uint64_t)t.tv_sec + 11644473600ull) * 10000000ull + (uint64_t)t.tv_nsec / 100;
    return FILETIME{(DWORD)(uint32_t)v, (DWORD)(uint32_t)(v >> 32)};
}
inline DWORD GetFileAttributesA(const char* p) {
    struct stat st;
    if (!p || stat(p, &st)) return INVALID_FILE_ATTRIBUTES;
    return S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
}
enum { GetFileExInfoStandard = 0 };
struct WIN32_FILE_ATTRIBUTE_DATA {
    DWORD dwFileAttributes;
    FILETIME ftCreationTime, ftLastAccessTime, ftLastWriteTime;
    DWORD nFileSizeHigh, nFileSizeLow;
};
inline BOOL GetFileAttributesExA(const char* p, int, WIN32_FILE_ATTRIBUTE_DATA* d) {
    struct stat st;
    if (!p || stat(p, &st)) return 0;
    d->dwFileAttributes = S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    d->ftCreationTime = d->ftLastAccessTime = d->ftLastWriteTime = plat_filetime(st.st_mtim);
    d->nFileSizeHigh = (DWORD)(uint32_t)((uint64_t)st.st_size >> 32);
    d->nFileSizeLow = (DWORD)(uint32_t)st.st_size;
    return 1;
}
inline BOOL DeleteFileA(const char* p) { return unlink(p) == 0; }
inline BOOL MoveFileExA(const char* de, const char* vers, DWORD) { return rename(de, vers) == 0; }
inline BOOL CreateDirectoryA(const char* p, void*) { return mkdir(p, 0755) == 0; }
inline BOOL SetEnvironmentVariableA(const char* n, const char* v) { return (v ? setenv(n, v, 1) : unsetenv(n)) == 0; }

// FindFirstFileA / FindNextFileA : motif « dossier/…*.ext » (joker dans le dernier élément seulement)
struct WIN32_FIND_DATAA {
    DWORD dwFileAttributes;
    FILETIME ftCreationTime, ftLastAccessTime, ftLastWriteTime;
    DWORD nFileSizeHigh, nFileSizeLow;
    char cFileName[MAX_PATH];
};
struct PlatRecherche {
    DIR* d;
    std::string dossier, motif;
};
// The renderer currently enumerates "*.spv". Match directory-entry names
// locally because the console C library does not export fnmatch.
inline bool sar_glob_name(const char *pattern, const char *name) {
    const char *star = nullptr;
    const char *retry = nullptr;
    while (*name) {
        if (*pattern == '*') {
            star = ++pattern;
            retry = name;
        } else if (*pattern == '?' || *pattern == *name) {
            ++pattern;
            ++name;
        } else if (star) {
            pattern = star;
            name = ++retry;
        } else {
            return false;
        }
    }
    while (*pattern == '*') ++pattern;
    return *pattern == 0;
}
inline bool plat_recherche_suivante(PlatRecherche* r, WIN32_FIND_DATAA* fd) {
    while (dirent* e = readdir(r->d)) {
        if (!sar_glob_name(r->motif.c_str(), e->d_name)) continue;
        struct stat st;
        const std::string p = r->dossier + e->d_name;
        if (stat(p.c_str(), &st)) continue;
        memset(fd, 0, sizeof *fd);
        fd->dwFileAttributes = S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
        fd->ftCreationTime = fd->ftLastAccessTime = fd->ftLastWriteTime = plat_filetime(st.st_mtim);
        fd->nFileSizeHigh = (DWORD)(uint32_t)((uint64_t)st.st_size >> 32);
        fd->nFileSizeLow = (DWORD)(uint32_t)st.st_size;
        snprintf(fd->cFileName, sizeof fd->cFileName, "%s", e->d_name);
        return true;
    }
    return false;
}
inline HANDLE FindFirstFileA(const char* motif, WIN32_FIND_DATAA* fd) {
    const std::string m = motif;
    const size_t k = m.find_last_of('/');
    auto* r = new PlatRecherche{nullptr, k == std::string::npos ? std::string("./") : m.substr(0, k + 1),
                                k == std::string::npos ? m : m.substr(k + 1)};
    r->d = opendir(r->dossier.c_str());
    if (!r->d || !plat_recherche_suivante(r, fd)) {
        if (r->d) closedir(r->d);
        delete r;
        return INVALID_HANDLE_VALUE;
    }
    return r;
}
inline BOOL FindNextFileA(HANDLE h, WIN32_FIND_DATAA* fd) { return plat_recherche_suivante((PlatRecherche*)h, fd); }
inline BOOL FindClose(HANDLE h) {
    auto* r = (PlatRecherche*)h;
    if (r && r != INVALID_HANDLE_VALUE) {
        closedir(r->d);
        delete r;
    }
    return 1;
}

// ---------------------------------------------------------------- mémoire d'un processus (journal, surveillance)
// GetCurrentProcess() : pseudo-poignée ; un autre processus est désigné par son pid (precompile_enfant, vk_render.cpp)
inline HANDLE GetCurrentProcess() { return (HANDLE)(intptr_t)-1; }
// Fils : priorité d'un fil (le préchauffage de l'arène de transit tourne en priorité basse), par sa valeur nice
#define THREAD_PRIORITY_BELOW_NORMAL (-1)
inline HANDLE GetCurrentThread() { return (HANDLE)(intptr_t)-2; }
inline BOOL SetThreadPriority(HANDLE, int request) {
    int policy;
    struct sched_param param{};
    if (pthread_getschedparam(pthread_self(), &policy, &param)) return 0;
    int minimum = sched_get_priority_min(policy);
    if (request >= 0 || minimum < 0 || param.sched_priority <= minimum) return 0;
    --param.sched_priority;
    return pthread_setschedparam(pthread_self(), policy, &param) == 0;
}

// Protection de pages (suivi des sommets RECOMP_VB_VRAM) : mprotect, ancienne protection non relue
#define PAGE_READONLY 0x02u
#define PAGE_READWRITE 0x04u
inline BOOL VirtualProtect(void* a, size_t n, DWORD prot, DWORD* avant) {
    if (avant) *avant = PAGE_READWRITE;
    return mprotect(a, n, prot == PAGE_READONLY ? PROT_READ : PROT_READ | PROT_WRITE) == 0;
}
#include <signal.h>
extern "C" const char *host_data_root(void);
extern "C" const char *host_build_root(void);

extern "C" uint64_t guest_committed(void);
extern "C" uint64_t guest_commit_budget(void);
namespace hos { uint64_t ps5_direct_headroom(); }
