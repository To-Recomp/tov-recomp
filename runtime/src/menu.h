// The in-game menu: To-Recomp/overlay (F1, the pad's Guide button or Back + Start) over the Vulkan presentation, and the
// player's settings it edits. All calls come from the command-processor thread, which owns the window. GPL v3, see ../../LICENSE.
#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>

union SDL_Event;
struct SDL_Window;

namespace tov::menu {

struct Device {
    VkInstance instance;
    VkPhysicalDevice physical_device;
    VkDevice device;
    uint32_t queue_family;
    VkQueue queue;
    VkFormat color_format;
    uint32_t image_count;
};

// Reads the settings and starts the overlay. Without a manifest (recomplauncher.json next to the program, or
// TOREC_MANIFEST) or in a build without the overlay, the game runs with the default settings.
void Init(SDL_Window* window, const Device& device);
// True when the menu consumed the event.
bool OnEvent(const SDL_Event& event);
// The swapchain image (in COLOR_ATTACHMENT_OPTIMAL) about to be presented.
void Draw(VkCommandBuffer cmd, VkImageView view, VkExtent2D extent);
// The folder of settings.toml and input.toml (--config, else RECOMPLAUNCHER_DATA, else the user's configuration folder).
void SetConfigDir(const char* dir);

}  // namespace tov::menu
