// The player's settings the runtime applies live. menu.cpp fills them from settings.toml and input.toml (the in-game
// overlay or the launcher edits those files); without the overlay they keep the defaults below. GPL v3, see ../../LICENSE.
#pragma once

#include <atomic>
#include <mutex>
#include <string>

namespace tov::settings {

inline std::atomic<bool> stretch{false};     // video/aspect = "stretch": fill the window instead of keeping 16:9
inline std::atomic<bool> vsync{true};        // video/vsync
inline std::atomic<float> volume{1.0f};      // audio/volume, 0..1
inline std::atomic<float> deadzone{0.0f};    // stick_deadzone (input.toml), 0..0.5, on top of the game's own

// audio/device: the name of the output device, empty = the system's. `audio_device_changes` goes up on every change.
inline std::mutex audio_device_mutex;
inline std::string audio_device;
inline std::atomic<unsigned> audio_device_changes{0};

}  // namespace tov::settings
