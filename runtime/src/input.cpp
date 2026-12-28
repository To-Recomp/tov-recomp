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
#include <utility>
#include <vector>

#include "guest.h"
#include "renderer.h"
#include "settings.h"

using namespace tov;

namespace tov::input {
namespace {

std::mutex g_mutex;
SDL_Gamepad* g_gamepad = nullptr;
SDL_JoystickID g_gamepad_id = 0;
bool g_keys[SDL_SCANCODE_COUNT] = {};
Pad g_last;
uint32_t g_packet = 0;

// What a binding can drive. The first 16 are bits of XINPUT_GAMEPAD.wButtons (in the order of kControls), then the
// triggers and the stick directions.
enum Target { kButton, kLeftTrigger, kRightTrigger, kLsUp, kLsDown, kLsLeft, kLsRight, kRsUp, kRsDown, kRsLeft, kRsRight };
struct Control { const char* name; Target target; uint16_t bit; const char* keys; const char* pad; };
// The default layout, the same as packaging/recomplauncher.json: keys by their place on a US keyboard ("|" between two).
constexpr Control kControls[] = {
    {"a", kButton, kA, "J|Space", "A"}, {"b", kButton, kB, "K|Backspace", "B"}, {"x", kButton, kX, "U", "X"}, {"y", kButton, kY, "I", "Y"},
    {"lb", kButton, kLeftShoulder, "Q", "LB"}, {"rb", kButton, kRightShoulder, "E", "RB"},
    {"lt", kLeftTrigger, 0, "R", "LT"}, {"rt", kRightTrigger, 0, "F", "RT"},
    {"start", kButton, kStart, "Return|Keypad Enter", "Start"}, {"back", kButton, kBack, "Tab", "Back"},
    {"l3", kButton, kLeftThumb, "", "L3"}, {"r3", kButton, kRightThumb, "", "R3"},
    {"dpad_up", kButton, kDpadUp, "Up", "D-pad Up"}, {"dpad_down", kButton, kDpadDown, "Down", "D-pad Down"},
    {"dpad_left", kButton, kDpadLeft, "Left", "D-pad Left"}, {"dpad_right", kButton, kDpadRight, "Right", "D-pad Right"},
    {"stick_up", kLsUp, 0, "W", ""}, {"stick_down", kLsDown, 0, "S", ""}, {"stick_left", kLsLeft, 0, "A", ""}, {"stick_right", kLsRight, 0, "D", ""},
    {"rstick_up", kRsUp, 0, "", ""}, {"rstick_down", kRsDown, 0, "", ""}, {"rstick_left", kRsLeft, 0, "", ""}, {"rstick_right", kRsRight, 0, "", ""},
};

// A pad input: a button, or one of the two triggers past half way.
struct PadInput { const char* name; int button; int axis; };
constexpr PadInput kPadInputs[] = {
    {"A", SDL_GAMEPAD_BUTTON_SOUTH, -1}, {"B", SDL_GAMEPAD_BUTTON_EAST, -1}, {"X", SDL_GAMEPAD_BUTTON_WEST, -1}, {"Y", SDL_GAMEPAD_BUTTON_NORTH, -1},
    {"LB", SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, -1}, {"RB", SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, -1},
    {"LT", -1, SDL_GAMEPAD_AXIS_LEFT_TRIGGER}, {"RT", -1, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER},
    {"Start", SDL_GAMEPAD_BUTTON_START, -1}, {"Back", SDL_GAMEPAD_BUTTON_BACK, -1},
    {"L3", SDL_GAMEPAD_BUTTON_LEFT_STICK, -1}, {"R3", SDL_GAMEPAD_BUTTON_RIGHT_STICK, -1},
    {"D-pad Up", SDL_GAMEPAD_BUTTON_DPAD_UP, -1}, {"D-pad Down", SDL_GAMEPAD_BUTTON_DPAD_DOWN, -1},
    {"D-pad Left", SDL_GAMEPAD_BUTTON_DPAD_LEFT, -1}, {"D-pad Right", SDL_GAMEPAD_BUTTON_DPAD_RIGHT, -1},
};

struct KeyBind { SDL_Scancode key; const Control* control; };
struct PadBind { const PadInput* input; const Control* control; };
std::vector<KeyBind> g_key_binds;  // g_mutex
std::vector<PadBind> g_pad_binds;  // g_mutex
bool g_bound = false;

const PadInput* FindPadInput(const std::string& name) {
    for (const PadInput& i : kPadInputs)
        if (name == i.name) return &i;
    return nullptr;
}

void Bind(const Control& c, const std::string& key_or_pad, bool pad) {
    if (pad) {
        if (const PadInput* i = FindPadInput(key_or_pad)) g_pad_binds.push_back({i, &c});
    } else if (const SDL_Scancode k = SDL_GetScancodeFromName(key_or_pad.c_str()); k != SDL_SCANCODE_UNKNOWN) {
        g_key_binds.push_back({k, &c});
    }
}

void BindDefaults() {  // g_mutex held
    g_bound = true;
    for (const Control& c : kControls)
        for (const bool pad : {false, true}) {
            const std::string names = pad ? c.pad : c.keys;
            for (size_t from = 0; from < names.size();) {
                const size_t end = std::min(names.find('|', from), names.size());
                Bind(c, names.substr(from, end - from), pad);
                from = end + 1;
            }
        }
}

bool Down(const PadInput& i) {
    if (i.axis >= 0) return SDL_GetGamepadAxis(g_gamepad, SDL_GamepadAxis(i.axis)) > 16000;
    return SDL_GetGamepadButton(g_gamepad, SDL_GamepadButton(i.button));
}

void Press(Pad& p, const Control& c) {
    switch (c.target) {
        case kButton: p.buttons |= c.bit; break;
        case kLeftTrigger: p.left_trigger = 255; break;
        case kRightTrigger: p.right_trigger = 255; break;
        case kLsUp: p.ly = 32767; break;
        case kLsDown: p.ly = -32767; break;
        case kLsLeft: p.lx = -32767; break;
        case kLsRight: p.lx = 32767; break;
        case kRsUp: p.ry = 32767; break;
        case kRsDown: p.ry = -32767; break;
        case kRsLeft: p.rx = -32767; break;
        case kRsRight: p.rx = 32767; break;
    }
}

void DeadZone(int16_t& x, int16_t& y) {
    const float zone = settings::deadzone * 32767.0f;
    if (zone > 0 && float(x) * x + float(y) * y <= zone * zone) x = y = 0;
}

bool g_suspended = false, g_wait_release = false, g_menu_reserved = false, g_menu_down = false, g_menu_request = false;
enum class CaptureState { None, Key, Pad };
CaptureState g_capture = CaptureState::None;
bool g_capture_armed = false;  // pad: every input was released since the capture began
std::string g_captured;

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

// The pad as the player holds it, before what the menu does to it.
Pad Read() {  // g_mutex held
    if (!g_bound) BindDefaults();
    Pad p;
    if (g_gamepad) {
        p.lx = Axis(SDL_GAMEPAD_AXIS_LEFTX);
        p.ly = int16_t(-std::max<int>(Axis(SDL_GAMEPAD_AXIS_LEFTY), -32767));  // SDL: down is positive; XInput: up is positive
        p.rx = Axis(SDL_GAMEPAD_AXIS_RIGHTX);
        p.ry = int16_t(-std::max<int>(Axis(SDL_GAMEPAD_AXIS_RIGHTY), -32767));
        DeadZone(p.lx, p.ly);
        DeadZone(p.rx, p.ry);
        for (const PadBind& b : g_pad_binds) {
            if (b.control->target == kLeftTrigger && b.input->axis >= 0)  // a trigger on a trigger keeps its travel
                p.left_trigger = std::max(p.left_trigger, uint8_t(std::max<int>(Axis(SDL_GamepadAxis(b.input->axis)), 0) >> 7));
            else if (b.control->target == kRightTrigger && b.input->axis >= 0)
                p.right_trigger = std::max(p.right_trigger, uint8_t(std::max<int>(Axis(SDL_GamepadAxis(b.input->axis)), 0) >> 7));
            else if (Down(*b.input))
                Press(p, *b.control);
        }
        if (SDL_GetGamepadButton(g_gamepad, SDL_GAMEPAD_BUTTON_GUIDE)) p.buttons |= kGuide;
    }
    for (const KeyBind& b : g_key_binds)
        if (g_keys[b.key]) Press(p, *b.control);
    p.buttons |= ScriptedButtons(&p.lx, &p.ly);
    p.buttons |= FileButtons(&p.lx, &p.ly);
    return p;
}

// What the game sees.
Pad Filtered() {  // g_mutex held
    Pad p = Read();
    if (g_menu_reserved) {
        const bool menu = (p.buttons & kGuide) || (p.buttons & (kBack | kStart)) == (kBack | kStart);
        if (menu && !g_menu_down) g_menu_request = true;
        g_menu_down = menu;
        p.buttons &= ~kGuide;
        if (menu) g_wait_release = true;  // the combination is the menu's: the game gets neither half once both are down
    }
    if (g_suspended) return Pad{};
    if (g_wait_release) {
        if (p.buttons || p.left_trigger > 30 || p.right_trigger > 30) return Pad{};
        g_wait_release = false;
    }
    return p;
}

}  // namespace

void OnEvent(const SDL_Event& ev) {
    std::lock_guard lock(g_mutex);
    switch (ev.type) {
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP:
            if (g_capture == CaptureState::Key && ev.type == SDL_EVENT_KEY_DOWN && !ev.key.repeat) {
                // F1 and F11 belong to the menu and the window.
                if (ev.key.scancode != SDL_SCANCODE_F1 && ev.key.scancode != SDL_SCANCODE_F11) {
                    g_captured = SDL_GetScancodeName(ev.key.scancode);
                    g_capture = CaptureState::None;
                }
                return;
            }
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
    const Pad p = Filtered();
    if (!(p == g_last)) { g_last = p; ++g_packet; }
    if (packet) *packet = g_packet;
    return p;
}

void SetBindings(const Bindings& bindings) {
    std::lock_guard lock(g_mutex);
    g_bound = true;
    g_key_binds.clear();
    g_pad_binds.clear();
    for (const auto& [key, names] : bindings) {
        const size_t slash = key.find('/');
        const bool pad = key.compare(0, slash, "gamepad") == 0;
        for (const Control& c : kControls)
            if (key.substr(slash + 1) == c.name)
                for (const std::string& name : names) Bind(c, name, pad);
    }
}

void ReserveMenuButtons() {
    std::lock_guard lock(g_mutex);
    g_menu_reserved = true;
}

bool TakeMenuRequest() {
    std::lock_guard lock(g_mutex);
    Filtered();  // the game may not be polling (a loading screen)
    return std::exchange(g_menu_request, false);
}

void SetSuspended(bool suspended) {
    std::lock_guard lock(g_mutex);
    if (g_suspended && !suspended) g_wait_release = true;
    g_suspended = suspended;
}

void BeginCapture(bool pad) {
    std::lock_guard lock(g_mutex);
    g_capture = pad ? CaptureState::Pad : CaptureState::Key;
    g_capture_armed = false;
    g_captured.clear();
}

bool Capturing() {
    std::lock_guard lock(g_mutex);
    return g_capture != CaptureState::None || !g_captured.empty();
}

bool PollCapture(std::string& name) {
    std::lock_guard lock(g_mutex);
    if (g_capture == CaptureState::Pad && g_gamepad) {
        const PadInput* down = nullptr;
        for (const PadInput& i : kPadInputs)
            if (Down(i)) { down = &i; break; }
        if (!down) g_capture_armed = true;  // the button that started the capture is still held at first
        else if (g_capture_armed) {
            g_captured = down->name;
            g_capture = CaptureState::None;
        }
    }
    if (g_captured.empty()) return false;
    name = std::exchange(g_captured, {});
    return true;
}

void CancelCapture() {
    std::lock_guard lock(g_mutex);
    g_capture = CaptureState::None;
    g_captured.clear();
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
