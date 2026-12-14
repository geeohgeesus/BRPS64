#include "ps5host.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INI_KEYS 32
#define INI_KEY 32
#define INI_VAL 64

struct ini_ent {
    char key[INI_KEY];
    char val[INI_VAL];
    int used;
};

static struct ini_ent g_ini[INI_KEYS];

static void trim(char *s) {
    char *e;
    while (*s == ' ' || *s == '\t') {
        memmove(s, s + 1, strlen(s));
    }
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n' || e[-1] == '\r')) {
        *--e = '\0';
    }
}

static void set_key(const char *key, const char *val) {
    int i;
    for (i = 0; i < INI_KEYS; i++) {
        if (g_ini[i].used && strcmp(g_ini[i].key, key) == 0) {
            snprintf(g_ini[i].val, sizeof g_ini[i].val, "%s", val);
            return;
        }
    }
    for (i = 0; i < INI_KEYS; i++) {
        if (!g_ini[i].used) {
            g_ini[i].used = 1;
            snprintf(g_ini[i].key, sizeof g_ini[i].key, "%s", key);
            snprintf(g_ini[i].val, sizeof g_ini[i].val, "%s", val);
            return;
        }
    }
}

void host_ini_load(const char *path) {
    FILE *fp;
    char line[256];
    memset(g_ini, 0, sizeof g_ini);
    fp = fopen(path, "r");
    if (!fp) {
        return;
    }
    while (fgets(line, sizeof line, fp)) {
        char *eq;
        trim(line);
        if (line[0] == '\0' || line[0] == '#' || line[0] == ';' || line[0] == '[') {
            continue;
        }
        eq = strchr(line, '=');
        if (!eq) {
            continue;
        }
        *eq = '\0';
        trim(line);
        trim(eq + 1);
        if (line[0] == '\0') {
            continue;
        }
        set_key(line, eq + 1);
    }
    fclose(fp);
}

int host_ini_int(const char *key, int fallback) {
    int i;
    for (i = 0; i < INI_KEYS; i++) {
        if (g_ini[i].used && strcmp(g_ini[i].key, key) == 0) {
            return (int)strtol(g_ini[i].val, NULL, 0);
        }
    }
    return fallback;
}
