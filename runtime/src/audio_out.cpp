// Host audio output for the frames the guest submits to the render driver. GPL v3, see ../../LICENSE.
#include "audio_out.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>

#include <string>

#include "guest.h"
#include "settings.h"

namespace tov::audio {
namespace {
constexpr int kSamples = 256, kChannels = 6, kRate = 48000;
SDL_AudioStream* g_stream = nullptr;
unsigned g_device_seen = 0;
bool g_opened = false;

// The device named by the settings, else the system's default.
SDL_AudioDeviceID ChosenDevice() {
    std::string wanted;
    {
        std::lock_guard lock(settings::audio_device_mutex);
        wanted = settings::audio_device;
    }
    SDL_AudioDeviceID found = SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
    int n = 0;
    if (!wanted.empty())
        if (SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&n)) {
            for (int i = 0; i < n; ++i) {
                const char* name = SDL_GetAudioDeviceName(ids[i]);
                if (name && wanted == name) found = ids[i];
            }
            SDL_free(ids);
        }
    return found;
}

void Open() {
    if (getenv("TOV_NO_AUDIO")) return;
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        fprintf(stderr, "[tov] SDL audio: %s\n", SDL_GetError());
        return;
    }
    const SDL_AudioSpec spec{SDL_AUDIO_F32, 2, kRate};
    g_stream = SDL_OpenAudioDeviceStream(ChosenDevice(), &spec, nullptr, nullptr);
    if (!g_stream) {
        fprintf(stderr, "[tov] SDL audio stream: %s\n", SDL_GetError());
        return;
    }
    SDL_ResumeAudioStreamDevice(g_stream);
}
}  // namespace

void SubmitFrame(uint32_t guest_samples) {
    const unsigned changes = settings::audio_device_changes;
    if (!g_opened || changes != g_device_seen) {  // one guest thread submits the frames
        if (g_stream) SDL_DestroyAudioStream(g_stream);
        g_stream = nullptr;
        g_opened = true;
        g_device_seen = changes;
        Open();
    }
    static FILE* dump = getenv("TOV_AUDIO_DUMP") ? fopen(getenv("TOV_AUDIO_DUMP"), "wb") : nullptr;  // raw stereo float32, 48 kHz
    if (!g_stream && !dump) return;
    float out[kSamples * 2];
    constexpr float kMix = 0.7071f;
    for (int i = 0; i < kSamples; ++i) {
        float c[kChannels];
        for (int k = 0; k < kChannels; ++k) {
            const uint32_t raw = Load32(guest_samples + 4 * (k * kSamples + i));  // one run of 256 samples per channel
            memcpy(&c[k], &raw, 4);
        }
        // front L/R, centre, LFE, surround L/R
        out[2 * i] = std::clamp(c[0] + kMix * c[2] + 0.5f * c[3] + kMix * c[4], -1.0f, 1.0f);
        out[2 * i + 1] = std::clamp(c[1] + kMix * c[2] + 0.5f * c[3] + kMix * c[5], -1.0f, 1.0f);
    }
    if (dump) fwrite(out, sizeof(out), 1, dump);  // the game's mix, before the player's volume
    if (!g_stream) return;
    if (const float volume = settings::volume; volume < 1.0f)
        for (float& v : out) v *= volume;
    // The console pulls a frame every 5.33 ms; keep at most ~100 ms queued so a stalled host does not build up latency.
    if (SDL_GetAudioStreamQueued(g_stream) > int(kRate * 2 * sizeof(float) / 10)) SDL_ClearAudioStream(g_stream);
    SDL_PutAudioStreamData(g_stream, out, sizeof(out));
}

}  // namespace tov::audio
