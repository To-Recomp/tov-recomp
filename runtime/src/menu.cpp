// The host of To-Recomp/overlay for this runtime: reads the settings it applies, lists the audio devices, captures keys
// and buttons for rebinding and holds the game's controller still while the menu is open. GPL v3, see ../../LICENSE.
#include "menu.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "input.h"
#include "settings.h"

#ifdef TOV_HAVE_OVERLAY
#include "torecomp/overlay/vulkan.h"
#endif

namespace tov::menu {
namespace {
std::string g_config_dir;
}

void SetConfigDir(const char* dir) { g_config_dir = dir; }

#ifdef TOV_HAVE_OVERLAY

namespace {
namespace ov = torecomp::overlay;
namespace fs = std::filesystem;

std::string Env(const char* name) {
    const char* v = getenv(name);
    return v ? v : "";
}

std::string ConfigDir() {
    if (!g_config_dir.empty()) return g_config_dir;
    if (const std::string v = Env("RECOMPLAUNCHER_DATA"); !v.empty()) return v;
#ifdef _WIN32
    return Env("APPDATA") + "/tov-recomp";
#else
    if (const std::string v = Env("XDG_CONFIG_HOME"); !v.empty()) return v + "/tov-recomp";
    return Env("HOME") + "/.config/tov-recomp";
#endif
}

// A TOML string as written ("\"fit\"" or "'fit'") to its value; other text is returned as it is.
std::string Unquote(const std::string& s) {
    if (s.size() < 2 || (s.front() != '"' && s.front() != '\'') || s.back() != s.front()) return s;
    std::string out;
    for (size_t i = 1; i + 1 < s.size(); ++i) {
        if (s.front() == '"' && s[i] == '\\' && i + 2 < s.size()) ++i;
        out += s[i];
    }
    return out;
}

class Host final : public ov::Host {
public:
    ov::Instance* instance = nullptr;
    double game_fps = 0;
    VkExtent2D window{};

    // Everything is re-read: there are a dozen values and this only runs at start and when the player changes one.
    void Apply() {
        const auto text = [&](const char* config, const char* key) {
            const auto v = instance->raw(config, key);
            return v ? Unquote(*v) : std::string();
        };
        const auto number = [&](const char* config, const char* key, float fallback) {
            const std::string v = text(config, key);
            return v.empty() ? fallback : std::strtof(v.c_str(), nullptr);
        };
        settings::stretch = text("main", "video/aspect") == "stretch";
        settings::vsync = text("main", "video/vsync") != "false";
        settings::volume = std::clamp(number("main", "audio/volume", 1.0f), 0.0f, 1.0f);
        settings::deadzone = std::clamp(number("input", "stick_deadzone", 0.0f), 0.0f, 0.5f);
        const std::string device = text("main", "audio/device");
        {
            std::lock_guard lock(settings::audio_device_mutex);
            if (device != settings::audio_device) {
                settings::audio_device = device;
                ++settings::audio_device_changes;
            }
        }
        // Only on a change of the setting: F11 toggles the window without writing it.
        const bool fullscreen = text("main", "video/fullscreen") == "true";
        if (fullscreen != fullscreen_) {
            fullscreen_ = fullscreen;
            SDL_SetWindowFullscreen(window_, fullscreen);
        }
        input::Bindings bindings;
        for (const ov::Setting& s : instance->manifest().settings) {
            if (s.kind != ov::ControlKind::Bindings) continue;
            for (const ov::BindingAction& action : s.bindings.actions) {
                std::vector<std::string> names = instance->keys(s, action);
                for (std::string& name : names)
                    if (const auto it = s.bindings.names.find(name); it != s.bindings.names.end()) name = it->second;
                bindings[action.key] = std::move(names);
            }
        }
        input::SetBindings(bindings);
    }

    void SetWindow(SDL_Window* window) { window_ = window; }

    std::vector<std::string> list(const std::string& name) override {
        std::vector<std::string> out;
        if (name != "audio.devices" || !SDL_InitSubSystem(SDL_INIT_AUDIO)) return out;
        int n = 0;
        if (SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&n)) {
            for (int i = 0; i < n; ++i)
                if (const char* device = SDL_GetAudioDeviceName(ids[i])) out.emplace_back(device);
            SDL_free(ids);
        }
        return out;
    }
    void changed(const ov::Setting&) override { Apply(); }
    void begin_capture(bool pad) override { input::BeginCapture(pad); }
    bool capturing() override { return input::Capturing(); }
    bool poll_capture(std::string& name) override { return input::PollCapture(name); }
    void cancel_capture() override { input::CancelCapture(); }
    void set_suspended(bool suspended) override { input::SetSuspended(suspended); }
    bool take_toggle_request() override { return input::TakeMenuRequest(); }
    void quit() override { std::_Exit(0); }  // as closing the window does
    bool stats(ov::HostStats& out) override {
        out.game_fps = game_fps;
        out.render = std::to_string(window.width) + "x" + std::to_string(window.height);
        return true;
    }

private:
    SDL_Window* window_ = nullptr;
    bool fullscreen_ = false;
};

Host g_host;
std::unique_ptr<ov::Overlay> g_overlay;
uint64_t g_fps_since = 0;
uint32_t g_frames = 0;
}  // namespace

void Init(SDL_Window* window, const Device& device) {
    ov::Options options;
    options.manifest_path = Env("TOREC_MANIFEST");
    const char* base = SDL_GetBasePath();
    if (options.manifest_path.empty()) options.manifest_path = std::string(base ? base : "") + "recomplauncher.json";
    options.paths.data = ConfigDir();
    options.paths.install = base ? base : "";
    options.host = &g_host;
    std::error_code ec;
    fs::create_directories(options.paths.data, ec);
    if (ec) fprintf(stderr, "[tov] cannot create %s: %s\n", options.paths.data.c_str(), ec.message().c_str());
    ov::VulkanDevice vk;
    vk.instance = device.instance;
    vk.physical_device = device.physical_device;
    vk.device = device.device;
    vk.queue_family = device.queue_family;
    vk.queue = device.queue;
    vk.color_format = device.color_format;
    vk.image_count = device.image_count;
    std::string error;
    g_host.SetWindow(window);
    g_overlay = ov::Overlay::create(window, vk, options, error);
    if (!g_overlay) {
        fprintf(stderr, "[tov] no in-game menu: %s\n", error.c_str());
        return;
    }
    g_host.instance = &g_overlay->instance();
    g_host.Apply();
    input::ReserveMenuButtons();
    fprintf(stderr, "[tov] in-game menu: F1 (settings in %s)\n", options.paths.data.c_str());
}

bool OnEvent(const SDL_Event& event) { return g_overlay && g_overlay->process_event(event); }

void Draw(VkCommandBuffer cmd, VkImageView view, VkExtent2D extent) {
    ++g_frames;
    const uint64_t now = SDL_GetTicks();
    if (now - g_fps_since >= 500) {
        g_host.game_fps = g_frames * 1000.0 / double(now - g_fps_since);
        g_fps_since = now;
        g_frames = 0;
    }
    if (!g_overlay) return;
    g_host.window = extent;
    g_overlay->draw(ov::VulkanFrame{cmd, view, extent}, g_host.game_fps);
}

#else

void Init(SDL_Window*, const Device&) {}
bool OnEvent(const SDL_Event&) { return false; }
void Draw(VkCommandBuffer, VkImageView, VkExtent2D) {}

#endif

}  // namespace tov::menu
