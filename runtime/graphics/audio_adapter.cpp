// Audio device backend for the pinned game's 48 kHz stereo mixer.
#include "audio_out.h"

#ifdef PS5_TARGET
extern "C" void ps5_audio_set_game_mixer(hos::audio_out::MixFn);
extern "C" int ps5_audio_device_active();
#endif

namespace hos::audio_out {
// Passing a null mixer disconnects it and waits for its last callback.
void start(MixFn mixer) {
#ifdef PS5_TARGET
    ps5_audio_set_game_mixer(mixer);
#else
    (void)mixer;
#endif
}
bool active() {
#ifdef PS5_TARGET
    return ps5_audio_device_active() != 0;
#else
    return false; // Desktop smoke tests use the upstream virtual audio clock.
#endif
}
} // namespace hos::audio_out
