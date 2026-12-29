#define _POSIX_C_SOURCE 200809L
#include "game_language.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Match the pinned SpaceAnimalsRecomp kLanguages, including regional variants.
 * The last column is the PS5 system language, not a game locale index. */
const BrLanguage br_languages[BR_LANG_COUNT] = {
    {"auto",    "FOLLOW PS5",           -1},
    {"ja",      "JAPANESE",               0},
    {"en-US",   "ENGLISH - US",           1},
    {"en-GB",   "ENGLISH - UK",          18},
    {"fr",      "FRENCH - FRANCE",        2},
    {"fr-CA",   "FRENCH - CANADA",       22},
    {"de",      "GERMAN",                 4},
    {"it",      "ITALIAN",                5},
    {"es",      "SPANISH - SPAIN",        3},
    {"es-419",  "SPANISH - LATAM"    ,   20},
    {"nl",      "DUTCH",                  6},
    {"pt",      "PORTUGUESE - PT"      ,  7},
    {"pt-BR",   "PORTUGUESE - BR"    ,   17},
    {"ru",      "RUSSIAN",                8},
    {"ko",      "KOREAN",                 9},
    {"zh-Hans", "CHINESE - SIMP."     ,  11},
    {"zh-Hant", "CHINESE - TRAD."      , 10},
};

static unsigned choice;  /* Last successful choice, shown in Settings. */
static unsigned active;  /* Fixed when the game starts, even if it asks twice. */
static unsigned system_choice = 2; /* en-US if the console language is unavailable */
unsigned br_language_choice(void) { return choice; }
const BrLanguage *br_system_language(void) { return &br_languages[system_choice]; }
const BrLanguage *br_game_language(void) {
    return active == BR_LANG_AUTO ? br_system_language() : &br_languages[active];
}

static int make_path(char *out, size_t size, const char *root, const char *suffix) {
    if (!root || !*root) return 0;
    int n = snprintf(out, size, "%s/language.ini%s", root, suffix);
    return n > 0 && (size_t)n < size;
}

int br_language_load(const char *root, int system_id) {
    active = choice = BR_LANG_AUTO;
    system_choice = 2;
    for (unsigned i = 1; i < BR_LANG_COUNT; ++i)
        if (br_languages[i].system_id == system_id) system_choice = i;

    char path[640], buf[64];
    if (!make_path(path, sizeof path, root, "")) return 0;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return 0;
    ssize_t n;
    do { n = read(fd, buf, sizeof buf); } while (n < 0 && errno == EINTR);
    close(fd);
    if (n <= 0 || n == (ssize_t)sizeof buf || memchr(buf, 0, (size_t)n)) return 0;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) --n;
    buf[n] = 0;
    if (strncmp(buf, "language=", 9)) return 0;
    for (unsigned i = 0; i < BR_LANG_COUNT; ++i) {
        if (!strcmp(buf + 9, br_languages[i].code)) {
            active = choice = i;
            return 1;
        }
    }
    return 0;
}

int br_language_save_next(const char *root, unsigned option) {
    if (option >= BR_LANG_COUNT) return 0;
    char path[640], tmp[640], line[32];
    if (!make_path(path, sizeof path, root, "") ||
        !make_path(tmp, sizeof tmp, root, ".part")) return 0;
    int n = snprintf(line, sizeof line, "language=%s\n", br_languages[option].code);
    if (n <= 0 || (size_t)n >= sizeof line) return 0;
    int fd = open(tmp, O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0) return 0;
    ssize_t sent = 0;
    while (sent < n) {
        ssize_t w = write(fd, line + sent, (size_t)(n - sent));
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) break;
        sent += w;
    }
    int ok = sent == n && fsync(fd) == 0;
    if (close(fd) != 0) ok = 0;
    if (!ok || rename(tmp, path) != 0) {
        unlink(tmp);
        return 0;
    }
    choice = option;
    return 1;
}

int br_language_select(const char *root, unsigned option, int save) {
    if (option >= BR_LANG_COUNT || (save && !br_language_save_next(root, option))) return 0;
    active = choice = option;
    return 1;
}
