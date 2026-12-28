// Controller input for the guest: SDL gamepad or keyboard turned into XInput state. GPL v3, see ../../LICENSE.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

union SDL_Event;

namespace tov::input {

// XINPUT_GAMEPAD button bits.
enum : uint16_t {
    kDpadUp = 0x0001, kDpadDown = 0x0002, kDpadLeft = 0x0004, kDpadRight = 0x0008, kStart = 0x0010, kBack = 0x0020,
    kLeftThumb = 0x0040, kRightThumb = 0x0080, kLeftShoulder = 0x0100, kRightShoulder = 0x0200, kGuide = 0x0400,
    kA = 0x1000, kB = 0x2000, kX = 0x4000, kY = 0x8000,
};

struct Pad {
    uint16_t buttons = 0;
    uint8_t left_trigger = 0, right_trigger = 0;
    int16_t lx = 0, ly = 0, rx = 0, ry = 0;
    bool operator==(const Pad& o) const {
        return buttons == o.buttons && left_trigger == o.left_trigger && right_trigger == o.right_trigger && lx == o.lx && ly == o.ly && rx == o.rx && ry == o.ry;
    }
};

// Called on the thread that owns the SDL window for every event; opens and closes gamepads, tracks the keyboard.
void OnEvent(const SDL_Event& ev);
// Current pad (gamepad if one is connected, merged with the keyboard) and its change counter (XINPUT_STATE.dwPacketNumber).
Pad Current(uint32_t* packet);
// "keyboard/<control>" -> SDL scancode names, "gamepad/<control>" -> pad input names ("A", "LB", "D-pad Up", "LT"...);
// the controls are those of packaging/recomplauncher.json. A control absent from the map has no input.
using Bindings = std::map<std::string, std::vector<std::string>>;
void SetBindings(const Bindings& bindings);
// The menu is there: the Guide button and Back + Start open it (TakeMenuRequest, once a press) and the game never sees Guide.
void ReserveMenuButtons();
bool TakeMenuRequest();
// While suspended the game sees a controller at rest; afterwards, until every button was let go.
void SetSuspended(bool suspended);
// Rebinding: the next key (pad = false) or the next pad button or trigger; PollCapture gives its name once.
void BeginCapture(bool pad);
bool Capturing();
bool PollCapture(std::string& name);
void CancelCapture();
// Starts the vibration of the connected gamepad; 0..65535 per motor.
void Rumble(uint16_t low, uint16_t high);

}  // namespace tov::input
