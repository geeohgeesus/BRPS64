#define _POSIX_C_SOURCE 200809L
#include "ps5host.h"
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

void ps5_audio_open(void);
void ps5_audio_start(void);
void ps5_audio_set_game_mixer(void (*mix)(float *, uint32_t));
int ps5_audio_device_active(void);

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t complete = PTHREAD_COND_INITIALIZER;
static int received;
static int disconnected;
static int done;
static int matched;
static int settings_ok;

void host_thread_set(int slot, uint64_t pc, const char *name) { (void)slot; (void)pc; (void)name; }
void host_log(const char *tag, const char *format, ...) { (void)tag; (void)format; }
void host_log_sync(const char *tag, const char *format, ...) { (void)tag; (void)format; }
int32_t sceAudioOutInit(void) { return 0; }
int32_t sceAudioOutOpen(int32_t user, int32_t type, int32_t index, uint32_t length,
                        uint32_t frequency, uint32_t format) {
    (void)user; (void)type; (void)index;
    settings_ok = length == 256 && frequency == 48000 && format == 1;
    return 41;
}

static void mix(float *stereo, uint32_t frames) {
    for (uint32_t i = 0; i < frames; ++i) {
        stereo[2 * i] = 0.5f;
        stereo[2 * i + 1] = -0.5f;
    }
    stereo[0] = -1.5f; stereo[1] = 1.5f; stereo[2] = NAN;
}

int32_t sceAudioOutOutput(int32_t handle, const void *data) {
    const int16_t *pcm = data;
    pthread_mutex_lock(&lock);
    if (!received) {
        matched = handle == 41 && ps5_audio_device_active() && pcm[0] == INT16_MIN &&
                  pcm[1] == INT16_MAX && pcm[2] == 0 && pcm[3] == -16383 &&
                  pcm[510] == 16383 && pcm[511] == -16383;
        received = 1;
        pthread_cond_broadcast(&complete);
        while (!disconnected) pthread_cond_wait(&complete, &lock);
        pthread_mutex_unlock(&lock);
        return 0;
    }
    for (size_t i = 0; i < 512; ++i) {
        if (pcm[i] != 0) matched = 0;
    }
    done = 1;
    pthread_cond_broadcast(&complete);
    pthread_mutex_unlock(&lock);
    return -1;
}

int main(void) {
    ps5_audio_open();
    ps5_audio_set_game_mixer(mix);
    ps5_audio_start();
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 3;
    pthread_mutex_lock(&lock);
    while (!received && !pthread_cond_timedwait(&complete, &lock, &deadline)) {}
    pthread_mutex_unlock(&lock);
    ps5_audio_set_game_mixer(NULL);
    pthread_mutex_lock(&lock);
    disconnected = 1;
    pthread_cond_broadcast(&complete);
    while (!done && !pthread_cond_timedwait(&complete, &lock, &deadline)) {}
    int ok = settings_ok && received && done && matched;
    pthread_mutex_unlock(&lock);
    if (ok) puts("Verified stereo PCM at 48 kHz and silence after mixer shutdown");
    return ok ? 0 : 1;
}
