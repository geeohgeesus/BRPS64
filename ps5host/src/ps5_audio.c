#include "ps5host.h"

#include <pthread.h>
#include <stdint.h>
#include <string.h>

extern int32_t sceAudioOutInit(void);
extern int32_t sceAudioOutOpen(int32_t user_id, int32_t type, int32_t index,
                               uint32_t len, uint32_t freq, uint32_t param);
extern int32_t sceAudioOutOutput(int32_t handle, const void *ptr);

#define GRAIN 256

static int32_t g_handle = -1;
static int16_t g_grain[GRAIN * 2];
static pthread_mutex_t g_mix = PTHREAD_MUTEX_INITIALIZER;
static int g_started;
static int g_active;
typedef void (*GameMixer)(float *, uint32_t);
static GameMixer g_game_mixer;

void ps5_audio_set_game_mixer(GameMixer mix) {
    pthread_mutex_lock(&g_mix);
    g_game_mixer = mix;
    pthread_mutex_unlock(&g_mix);
}

int ps5_audio_device_active(void) {
    return __atomic_load_n(&g_active, __ATOMIC_ACQUIRE);
}

static void *audio_main(void *arg) {
    (void)arg;
    host_thread_set(3, 0, "audio");
    __atomic_store_n(&g_active, 1, __ATOMIC_RELEASE);
    for (;;) {
        int16_t local[GRAIN * 2];
        pthread_mutex_lock(&g_mix);
        if (g_game_mixer) {
            float samples[GRAIN * 2];
            g_game_mixer(samples, GRAIN);
            pthread_mutex_unlock(&g_mix);
            for (unsigned i = 0; i < GRAIN * 2; ++i) {
                float value = samples[i];
                local[i] = value <= -1.0f ? INT16_MIN : value >= 1.0f ? INT16_MAX :
                           value == value ? (int16_t)(value * 32767.0f) : 0;
            }
        } else {
            memcpy(local, g_grain, sizeof local);
            memset(g_grain, 0, sizeof g_grain);
            pthread_mutex_unlock(&g_mix);
        }
        /* Blocks until the console has played this grain. Never called on a guest thread. */
        if (sceAudioOutOutput(g_handle, local) < 0) {
            __atomic_store_n(&g_active, 0, __ATOMIC_RELEASE);
            host_log("audio", "output failed");
            break;
        }
    }
    return NULL;
}

void ps5_audio_open(void) {
    int32_t rc = sceAudioOutInit();
    g_handle = sceAudioOutOpen(0xFF, 0, 0, GRAIN, 48000u, 1u);
    host_log_sync("audio", "init=%d handle=%d", (int)rc, (int)g_handle);
}

void ps5_audio_start(void) {
    pthread_t thread;
    if (g_started || g_handle < 0) {
        return;
    }
    g_started = 1;
    if (pthread_create(&thread, NULL, audio_main, NULL) != 0) {
        g_started = 0;
        host_log("audio", "output thread failed");
    }
}

int ps5_audio_push(const int16_t *stereo, uint32_t frames) {
    uint32_t n;
    if (!stereo || g_handle < 0) {
        return -1;
    }
    if (pthread_mutex_trylock(&g_mix) != 0) {
        return -1;
    }
    n = frames > GRAIN ? GRAIN : frames;
    memcpy(g_grain, stereo, n * 2u * sizeof(int16_t));
    pthread_mutex_unlock(&g_mix);
    return 0;
}
