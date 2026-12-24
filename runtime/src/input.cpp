// Controller input for the guest: SDL gamepad or keyboard turned into XInput state, and the XAM input imports. GPL v3, see ../../LICENSE.
#include "input.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "guest.h"
#include "renderer.h"

using namespace tov;

namespace tov::input {
namespace {

std::mutex g_mutex;
SDL_Gamepad* g_gamepad = nullptr;
SDL_JoystickID g_gamepad_id = 0;
bool g_keys[SDL_SCANCODE_COUNT] = {};
Pad g_last;
uint32_t g_packet = 0;

// Keyboard layout: arrows = D-pad, WASD = left stick, J/K/U/I = A/B/X/Y, Q/E = shoulders, R/F = triggers, Return = Start, Tab = Back.
struct KeyButton { SDL_Scancode key; uint16_t button; };
constexpr KeyButton kKeyButtons[] = {
    {SDL_SCANCODE_UP, kDpadUp}, {SDL_SCANCODE_DOWN, kDpadDown}, {SDL_SCANCODE_LEFT, kDpadLeft}, {SDL_SCANCODE_RIGHT, kDpadRight},
    {SDL_SCANCODE_RETURN, kStart}, {SDL_SCANCODE_KP_ENTER, kStart}, {SDL_SCANCODE_TAB, kBack},
    {SDL_SCANCODE_J, kA}, {SDL_SCANCODE_SPACE, kA}, {SDL_SCANCODE_K, kB}, {SDL_SCANCODE_BACKSPACE, kB}, {SDL_SCANCODE_U, kX}, {SDL_SCANCODE_I, kY},
    {SDL_SCANCODE_Q, kLeftShoulder}, {SDL_SCANCODE_E, kRightShoulder},
};

// TOV_INPUT_SCRIPT="<frame>:<button>:<hold frames>,..." presses buttons by itself at presented-frame numbers; for automated tests only.
// Buttons: a b x y start back up down left right lb rb; left stick: lup ldown lleft lright.
struct Scripted { int64_t at, hold; uint16_t button; int16_t lx, ly; };
std::vector<Scripted> LoadScript() {
    std::vector<Scripted> v;
    const char* e = getenv("TOV_INPUT_SCRIPT");
    if (!e) return v;
    static const struct { const char* name; uint16_t bit; } names[] = {
        {"a", kA}, {"b", kB}, {"x", kX}, {"y", kY}, {"start", kStart}, {"back", kBack}, {"up", kDpadUp}, {"down", kDpadDown},
        {"left", kDpadLeft}, {"right", kDpadRight}, {"lb", kLeftShoulder}, {"rb", kRightShoulder},
    };
    static const struct { const char* name; int16_t lx, ly; } sticks[] = {{"lup", 0, 32767}, {"ldown", 0, -32767}, {"lleft", -32767, 0}, {"lright", 32767, 0}};
    std::string s = e;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t end = s.find(',', pos);
        if (end == std::string::npos) end = s.size();
        const std::string item = s.substr(pos, end - pos);
        pos = end + 1;
        const size_t c1 = item.find(':'), c2 = item.find(':', c1 + 1);
        if (c1 == std::string::npos || c2 == std::string::npos) continue;
        const std::string name = item.substr(c1 + 1, c2 - c1 - 1);
        for (const auto& n : names)
            if (name == n.name) v.push_back({atoll(item.c_str()), atoll(item.c_str() + c2 + 1), n.bit, 0, 0});
        for (const auto& n : sticks)
            if (name == n.name) v.push_back({atoll(item.c_str()), atoll(item.c_str() + c2 + 1), 0, n.lx, n.ly});
    }
    return v;
}

uint16_t ScriptedButtons(int16_t* lx, int16_t* ly) {
    static const std::vector<Scripted> script = LoadScript();
    if (script.empty()) return 0;
    const int64_t frame = int64_t(gpu::renderer::FrameCounter());
    uint16_t b = 0;
    for (const auto& s : script)
        if (frame >= s.at && frame < s.at + s.hold) { b |= s.button; if (s.lx) *lx = s.lx; if (s.ly) *ly = s.ly; }
    return b;
}

// TOV_INPUT_FILE=<path>: the buttons named in that file (space separated, same names as the script) are held while it says so;
// rewrite the file to steer a running game by hand or from a tool (`echo "lup a" > path`, `: > path` releases everything).
uint16_t FileButtons(int16_t* lx, int16_t* ly) {
    static const char* path = getenv("TOV_INPUT_FILE");
    if (!path) return 0;
    static const struct { const char* name; uint16_t bit; } names[] = {
        {"a", kA}, {"b", kB}, {"x", kX}, {"y", kY}, {"start", kStart}, {"back", kBack}, {"up", kDpadUp}, {"down", kDpadDown},
        {"left", kDpadLeft}, {"right", kDpadRight}, {"lb", kLeftShoulder}, {"rb", kRightShoulder},
    };
    static const struct { const char* name; int16_t lx, ly; } sticks[] = {{"lup", 0, 32767}, {"ldown", 0, -32767}, {"lleft", -32767, 0}, {"lright", 32767, 0}};
    char text[256] = {};
    if (FILE* f = fopen(path, "r")) {
        fread(text, 1, sizeof(text) - 1, f);
        fclose(f);
    }
    uint16_t b = 0;
    for (char* tok = strtok(text, " \t\r\n"); tok; tok = strtok(nullptr, " \t\r\n")) {
        for (const auto& n : names)
            if (!strcmp(tok, n.name)) b |= n.bit;
        for (const auto& n : sticks)
            if (!strcmp(tok, n.name)) { if (n.lx) *lx = n.lx; if (n.ly) *ly = n.ly; }
    }
    return b;
}

void OpenFirstGamepad() {
    if (g_gamepad) return;
    int n = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&n);
    if (ids && n > 0) {
        g_gamepad = SDL_OpenGamepad(ids[0]);
        if (g_gamepad) {
            g_gamepad_id = ids[0];
            fprintf(stderr, "[tov] gamepad: %s\n", SDL_GetGamepadName(g_gamepad));
        }
    }
    SDL_free(ids);
}

int16_t Axis(SDL_GamepadAxis a) { return SDL_GetGamepadAxis(g_gamepad, a); }

Pad Read() {  // g_mutex held
    Pad p;
    if (g_gamepad) {
        struct Map { SDL_GamepadButton sdl; uint16_t bit; };
        static constexpr Map map[] = {
            {SDL_GAMEPAD_BUTTON_DPAD_UP, kDpadUp}, {SDL_GAMEPAD_BUTTON_DPAD_DOWN, kDpadDown}, {SDL_GAMEPAD_BUTTON_DPAD_LEFT, kDpadLeft},
            {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, kDpadRight}, {SDL_GAMEPAD_BUTTON_START, kStart}, {SDL_GAMEPAD_BUTTON_BACK, kBack},
            {SDL_GAMEPAD_BUTTON_LEFT_STICK, kLeftThumb}, {SDL_GAMEPAD_BUTTON_RIGHT_STICK, kRightThumb}, {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, kLeftShoulder},
            {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, kRightShoulder}, {SDL_GAMEPAD_BUTTON_GUIDE, kGuide}, {SDL_GAMEPAD_BUTTON_SOUTH, kA},
            {SDL_GAMEPAD_BUTTON_EAST, kB}, {SDL_GAMEPAD_BUTTON_WEST, kX}, {SDL_GAMEPAD_BUTTON_NORTH, kY},
        };
        for (const auto& m : map)
            if (SDL_GetGamepadButton(g_gamepad, m.sdl)) p.buttons |= m.bit;
        p.lx = Axis(SDL_GAMEPAD_AXIS_LEFTX);
        p.ly = int16_t(-std::max<int>(Axis(SDL_GAMEPAD_AXIS_LEFTY), -32767));  // SDL: down is positive; XInput: up is positive
        p.rx = Axis(SDL_GAMEPAD_AXIS_RIGHTX);
        p.ry = int16_t(-std::max<int>(Axis(SDL_GAMEPAD_AXIS_RIGHTY), -32767));
        p.left_trigger = uint8_t(std::max<int>(Axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER), 0) >> 7);
        p.right_trigger = uint8_t(std::max<int>(Axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER), 0) >> 7);
    }
    for (const auto& k : kKeyButtons)
        if (g_keys[k.key]) p.buttons |= k.button;
    p.buttons |= ScriptedButtons(&p.lx, &p.ly);
    p.buttons |= FileButtons(&p.lx, &p.ly);
    if (g_keys[SDL_SCANCODE_A]) p.lx = -32767;
    if (g_keys[SDL_SCANCODE_D]) p.lx = 32767;
    if (g_keys[SDL_SCANCODE_W]) p.ly = 32767;
    if (g_keys[SDL_SCANCODE_S]) p.ly = -32767;
    if (g_keys[SDL_SCANCODE_R]) p.left_trigger = 255;
    if (g_keys[SDL_SCANCODE_F]) p.right_trigger = 255;
    return p;
}

}  // namespace

void OnEvent(const SDL_Event& ev) {
    std::lock_guard lock(g_mutex);
    switch (ev.type) {
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP:
            if (ev.key.scancode < SDL_SCANCODE_COUNT) g_keys[ev.key.scancode] = ev.type == SDL_EVENT_KEY_DOWN;
            break;
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            memset(g_keys, 0, sizeof(g_keys));
            break;
        case SDL_EVENT_GAMEPAD_ADDED:
            OpenFirstGamepad();
            break;
        case SDL_EVENT_GAMEPAD_REMOVED:
            if (g_gamepad && ev.gdevice.which == g_gamepad_id) {
                SDL_CloseGamepad(g_gamepad);
                g_gamepad = nullptr;
                OpenFirstGamepad();
            }
            break;
        default:
            break;
    }
}

Pad Current(uint32_t* packet) {
    std::lock_guard lock(g_mutex);
    if (!g_gamepad) OpenFirstGamepad();
    const Pad p = Read();
    if (!(p == g_last)) { g_last = p; ++g_packet; }
    if (packet) *packet = g_packet;
    return p;
}

void Rumble(uint16_t low, uint16_t high) {
    std::lock_guard lock(g_mutex);
    if (g_gamepad) SDL_RumbleGamepad(g_gamepad, low, high, low || high ? 1000 : 0);
}

}  // namespace tov::input

namespace {
constexpr uint32_t kErrorSuccess = 0, kErrorDeviceNotConnected = 0x48F, kErrorEmpty = 0x10D2;
inline void Ret(PPCContext& ctx, uint32_t v) { ctx.r3.u64 = v; }

// The guest sees one controller on port 0 that is always plugged in (keyboard when no gamepad exists).
bool PortConnected(uint32_t user) { return user == 0 || user == 0xFF; }

// XINPUT_STATE: dwPacketNumber, then XINPUT_GAMEPAD { wButtons, bLeftTrigger, bRightTrigger, sThumbLX, sThumbLY, sThumbRX, sThumbRY }.
void WriteState(uint32_t at, const input::Pad& p, uint32_t packet) {
    Store32(at, packet);
    Store16(at + 4, p.buttons);
    *Ptr<uint8_t>(at + 6) = p.left_trigger;
    *Ptr<uint8_t>(at + 7) = p.right_trigger;
    Store16(at + 8, uint16_t(p.lx));
    Store16(at + 10, uint16_t(p.ly));
    Store16(at + 12, uint16_t(p.rx));
    Store16(at + 14, uint16_t(p.ry));
}

// Keystroke queue: one keystroke per button edge, as XInputGetKeystroke reports them.
struct Keystroke { uint16_t vk, flags; };
std::mutex g_ks_mutex;
std::deque<Keystroke> g_ks;
input::Pad g_ks_last;
std::chrono::steady_clock::time_point g_ks_repeat;
uint16_t g_ks_held = 0;

uint16_t VirtualKey(uint16_t bit) {  // VK_PAD_*
    switch (bit) {
        case input::kA: return 0x5800; case input::kB: return 0x5801; case input::kX: return 0x5802; case input::kY: return 0x5803;
        case input::kRightShoulder: return 0x5804; case input::kLeftShoulder: return 0x5805;
        case input::kDpadUp: return 0x5810; case input::kDpadDown: return 0x5811; case input::kDpadLeft: return 0x5812; case input::kDpadRight: return 0x5813;
        case input::kStart: return 0x5814; case input::kBack: return 0x5815; case input::kLeftThumb: return 0x5816; case input::kRightThumb: return 0x5817;
        default: return 0;
    }
}

void PumpKeystrokes() {  // g_ks_mutex held
    const input::Pad p = input::Current(nullptr);
    const uint16_t changed = p.buttons ^ g_ks_last.buttons;
    constexpr uint16_t kKeystrokeKeyDown = 1, kKeystrokeKeyUp = 2, kKeystrokeRepeat = 4;
    const auto now = std::chrono::steady_clock::now();
    for (uint16_t bit = 1; bit; bit <<= 1) {
        if (!(changed & bit) || !VirtualKey(bit)) continue;
        if (p.buttons & bit) { g_ks.push_back({VirtualKey(bit), kKeystrokeKeyDown}); g_ks_held = bit; g_ks_repeat = now + std::chrono::milliseconds(400); }
        else { g_ks.push_back({VirtualKey(bit), kKeystrokeKeyUp}); if (g_ks_held == bit) g_ks_held = 0; }
    }
    if (g_ks_held && (p.buttons & g_ks_held) && now >= g_ks_repeat) {
        g_ks.push_back({VirtualKey(g_ks_held), uint16_t(kKeystrokeKeyDown | kKeystrokeRepeat)});
        g_ks_repeat = now + std::chrono::milliseconds(80);
    }
    g_ks_last = p;
}
}  // namespace

// XamInputGetState(user, flags, XINPUT_STATE*)
PPC_FUNC(__imp__XamInputGetState) {
    if (!PortConnected(ctx.r3.u32)) { Ret(ctx, kErrorDeviceNotConnected); return; }
    uint32_t packet = 0;
    const input::Pad p = input::Current(&packet);
    if (ctx.r5.u32) WriteState(ctx.r5.u32, p, packet);
    Ret(ctx, kErrorSuccess);
}

// XamInputGetCapabilities(user, flags, XINPUT_CAPABILITIES*): type 1 (gamepad), subtype 1, flags 0, full-range gamepad and vibration.
PPC_FUNC(__imp__XamInputGetCapabilities) {
    if (!PortConnected(ctx.r3.u32)) { Ret(ctx, kErrorDeviceNotConnected); return; }
    if (ctx.r5.u32) {
        const uint32_t at = ctx.r5.u32;
        memset(Ptr<uint8_t>(at), 0, 20);
        *Ptr<uint8_t>(at) = 1;
        *Ptr<uint8_t>(at + 1) = 1;
        Store16(at + 2, 0);
        WriteState(at + 4, input::Pad{0xF3FF, 255, 255, -1, -1, -1, -1}, 0);  // which buttons and axes exist
        Store16(at + 16, 0xFFFF);  // left motor
        Store16(at + 18, 0xFFFF);  // right motor
    }
    Ret(ctx, kErrorSuccess);
}

// XamInputSetState(user, flags, XINPUT_VIBRATION*): wLeftMotorSpeed, wRightMotorSpeed.
PPC_FUNC(__imp__XamInputSetState) {
    if (!PortConnected(ctx.r3.u32)) { Ret(ctx, kErrorDeviceNotConnected); return; }
    if (ctx.r5.u32) input::Rumble(Load16(ctx.r5.u32), Load16(ctx.r5.u32 + 2));
    Ret(ctx, kErrorSuccess);
}

// XamInputGetKeystrokeEx(DWORD* user, flags, XINPUT_KEYSTROKE*): { VirtualKey, Unicode, Flags, UserIndex, HidCode }.
PPC_FUNC(__imp__XamInputGetKeystrokeEx) {
    std::lock_guard lock(g_ks_mutex);
    PumpKeystrokes();
    if (g_ks.empty() || !ctx.r5.u32) { Ret(ctx, kErrorEmpty); return; }
    const Keystroke k = g_ks.front();
    g_ks.pop_front();
    Store16(ctx.r5.u32, k.vk);
    Store16(ctx.r5.u32 + 2, 0);
    Store16(ctx.r5.u32 + 4, k.flags);
    *Ptr<uint8_t>(ctx.r5.u32 + 6) = 0;
    *Ptr<uint8_t>(ctx.r5.u32 + 7) = 0;
    if (ctx.r3.u32) Store32(ctx.r3.u32, 0);
    Ret(ctx, kErrorSuccess);
}
