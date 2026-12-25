// XAM (user, content, locale, loader) and a few xboxkrnl/Xex imports with no real backend yet: they report "no user, no
// device, English/Japanese console" so the game continues. GPL v3, see ../../LICENSE.
#include <algorithm>
#include <cmath>
#include <atomic>
#include <dirent.h>
#include <map>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <vector>
#include <chrono>
#include <cstdlib>
#include <thread>
#include <cstring>
#include <unistd.h>

#include "audio_out.h"
#include "xma.h"
#include "format.h"
#include "guest.h"

using namespace tov;

static inline void Ret(PPCContext& ctx, uint32_t v) { ctx.r3.u64 = v; }

constexpr uint32_t kErrorNoSuchUser = 0x525, kErrorDeviceNotConnected = 0x48F, kErrorNotFound = 0x490,
                   kErrorEmpty = 0x10D2, kErrorNoMoreFiles = 0x12;

// ---- users: one local profile, signed in on port 0 (what saving needs; no Live)
constexpr uint64_t kLocalXuid = 0xE000000000000001ull;  // offline XUIDs carry the 0xE0 prefix
constexpr uint32_t kSignedInLocally = 1;
bool LocalUser(uint32_t index) { return index == 0 || index == 0xFE || index == 0xFF; }

PPC_FUNC(__imp__XamUserGetSigninState) { Ret(ctx, LocalUser(ctx.r3.u32) ? kSignedInLocally : 0); }

// XamUserGetSigninInfo(user, flags, X_USER_SIGNIN_INFO*): xuid (8), flags (4), signin state (4), name (16).
PPC_FUNC(__imp__XamUserGetSigninInfo) {
    if (!LocalUser(ctx.r3.u32)) { Ret(ctx, kErrorNoSuchUser); return; }
    if (ctx.r5.u32) {
        memset(Ptr<uint8_t>(ctx.r5.u32), 0, 32);
        Store64(ctx.r5.u32, kLocalXuid);
        Store32(ctx.r5.u32 + 12, kSignedInLocally);
        memcpy(Ptr<char>(ctx.r5.u32 + 16), "Player", 7);
    }
    Ret(ctx, 0);
}
// XamUserGetXUID(user, type, uint64_t*)
PPC_FUNC(__imp__XamUserGetXUID) {
    if (!LocalUser(ctx.r3.u32)) { Ret(ctx, kErrorNoSuchUser); return; }
    if (ctx.r5.u32) Store64(ctx.r5.u32, kLocalXuid);
    Ret(ctx, 0);
}
PPC_FUNC(__imp__XamUserCheckPrivilege) { if (ctx.r5.u32) Store32(ctx.r5.u32, 1); Ret(ctx, 0); }
PPC_FUNC(__imp__XamUserAreUsersFriends) { if (ctx.r5.u32) Store32(ctx.r5.u32, 0); Ret(ctx, 0); }
PPC_FUNC(__imp__XamUserCreateStatsEnumerator) { Ret(ctx, kErrorNoSuchUser); }
PPC_FUNC(__imp__XamUserCreateAchievementEnumerator) { Ret(ctx, kErrorNoSuchUser); }

// ---- content: saves live in <save root>/content/<device>/<type>/<package>/ on the host; XamContentCreateEx mounts a package
// under its root name (resolved by kernel_file.cpp). One storage device exists, the host disk (id 1).
namespace tov {
extern std::string g_cache_root;
void MountContent(const std::string& name, const std::string& host);
bool UnmountContent(const std::string& name);
}  // namespace tov

namespace {
constexpr uint32_t kErrorSuccess = 0, kErrorFileNotFound = 2, kErrorAlreadyExists = 183, kErrorIoPending = 997, kErrorNoMoreFilesCode = 18;
constexpr uint32_t kDeviceHost = 1;
constexpr uint32_t kContentDataSize = 308;  // device id, content type, display name (128 UTF-16BE), file name (42), padding

std::string ContentRoot() {
    std::string dir = g_cache_root;
    const size_t slash = dir.find_last_of('/');
    dir = (slash == std::string::npos ? std::string(".") : dir.substr(0, slash)) + "/content";
    return dir;
}
std::string PackageDir(uint32_t type, const std::string& file) {
    char t[16];
    snprintf(t, sizeof(t), "%08x", type);
    return ContentRoot() + "/" + std::to_string(kDeviceHost) + "/" + t + "/" + file;
}
void MakeDirs(const std::string& path) {
    for (size_t i = 1; i <= path.size(); ++i)
        if (i == path.size() || path[i] == '/') mkdir(path.substr(0, i).c_str(), 0755);
}
std::string Utf16BeToUtf8(uint32_t guest, uint32_t units) {
    std::string out;
    for (uint32_t i = 0; i < units; ++i) {
        const uint32_t c = Load16(guest + 2 * i);
        if (!c) break;
        if (c < 0x80) out += char(c);
        else if (c < 0x800) { out += char(0xC0 | (c >> 6)); out += char(0x80 | (c & 0x3F)); }
        else { out += char(0xE0 | (c >> 12)); out += char(0x80 | ((c >> 6) & 0x3F)); out += char(0x80 | (c & 0x3F)); }
    }
    return out;
}
void Utf8ToUtf16Be(const std::string& s, uint32_t guest, uint32_t units) {
    uint32_t n = 0;
    for (size_t i = 0; i < s.size() && n + 1 < units;) {
        uint32_t c = uint8_t(s[i]);
        size_t len = c < 0x80 ? 1 : (c < 0xE0 ? 2 : 3);
        if (len == 1) {}
        else if (len == 2 && i + 1 < s.size()) c = ((c & 0x1F) << 6) | (uint8_t(s[i + 1]) & 0x3F);
        else if (len == 3 && i + 2 < s.size()) c = ((c & 0x0F) << 12) | ((uint8_t(s[i + 1]) & 0x3F) << 6) | (uint8_t(s[i + 2]) & 0x3F);
        Store16(guest + 2 * n++, uint16_t(c));
        i += len;
    }
    Store16(guest + 2 * n, 0);
}

// XOVERLAPPED: completion code (0x103 while pending), length, context, event handle, routine, routine context, extended error.
uint32_t CompleteOverlapped(uint32_t overlapped, uint32_t result, uint32_t length = 0) {
    if (!overlapped) return result;
    Store32(overlapped, result);
    Store32(overlapped + 4, length);
    Store32(overlapped + 24, result);
    if (const uint32_t event = Load32(overlapped + 12)) SignalEventHandle(event);
    return kErrorIoPending;
}

struct Enumerator { std::vector<std::string> entries; size_t next = 0; uint32_t type = 0; };
std::mutex g_enum_mutex;
std::map<uint32_t, Enumerator> g_enumerators;
uint32_t g_next_enum = 0xA000;

std::vector<std::string> ListPackages(uint32_t type) {
    std::vector<std::string> v;
    char t[16];
    snprintf(t, sizeof(t), "%08x", type);
    if (DIR* d = opendir((ContentRoot() + "/" + std::to_string(kDeviceHost) + "/" + t).c_str())) {
        while (dirent* e = readdir(d))
            if (e->d_name[0] != '.') v.push_back(e->d_name);
        closedir(d);
    }
    std::sort(v.begin(), v.end());
    return v;
}
}  // namespace

// XamContentCreateEx(user, root name, XCONTENT_DATA*, flags, disposition*, license mask*, cache size, content size, XOVERLAPPED*)
// flags low byte: 1 create new, 2 create always, 3 open existing, 4 open always, 5 truncate existing.
PPC_FUNC(__imp__XamContentCreateEx) {
    const std::string root = GuestString(ctx.r4.u32, 32);
    const uint32_t data = ctx.r5.u32, mode = ctx.r6.u32 & 0xFF, overlapped = Load32(ctx.r1.u32 + 0x54);
    const uint32_t type = Load32(data + 4);
    const std::string file = GuestString(data + 264, 42);
    const std::string dir = PackageDir(type, file);
    struct stat st;
    const bool exists = stat(dir.c_str(), &st) == 0;
    uint32_t result = kErrorSuccess, disposition = 2;
    if (mode == 3 && !exists) result = kErrorFileNotFound;
    else if (mode == 1 && exists) result = kErrorAlreadyExists;
    else if (mode == 5 && !exists) result = kErrorFileNotFound;
    else if (!exists) {
        MakeDirs(dir);
        const std::string name = Utf16BeToUtf8(data + 8, 128);
        if (FILE* f = fopen((dir + "/.display_name").c_str(), "wb")) { fwrite(name.data(), 1, name.size(), f); fclose(f); }
        disposition = 1;
    }
    if (result == kErrorSuccess) {
        tov::MountContent(root, dir);
        if (mode == 5) { std::string cmd = "find '" + dir + "' -mindepth 1 -not -name .display_name -delete"; if (system(cmd.c_str()) != 0) {} }
    }
    Log("XamContentCreateEx root '%s' type %u file '%s' mode %u -> %u (%s)\n", root.c_str(), type, file.c_str(), mode, result, dir.c_str());
    if (result == kErrorSuccess && ctx.r7.u32) Store32(ctx.r7.u32, disposition);
    if (result == kErrorSuccess && ctx.r8.u32) Store32(ctx.r8.u32, 1);
    Ret(ctx, CompleteOverlapped(overlapped, result));
}

PPC_FUNC(__imp__XamContentClose) {
    tov::UnmountContent(GuestString(ctx.r3.u32, 32));
    Ret(ctx, CompleteOverlapped(ctx.r4.u32, kErrorSuccess));
}

PPC_FUNC(__imp__XamContentGetDeviceState) {
    Ret(ctx, CompleteOverlapped(ctx.r4.u32, ctx.r3.u32 == kDeviceHost ? kErrorSuccess : kErrorDeviceNotConnected));
}

// XamContentGetDeviceData(device id, X_CONTENT_DEVICE_DATA*): id, type (1 = hard disk), total and free bytes, name (28 UTF-16BE)
PPC_FUNC(__imp__XamContentGetDeviceData) {
    if (ctx.r3.u32 != kDeviceHost) { Ret(ctx, kErrorDeviceNotConnected); return; }
    const uint32_t p = ctx.r4.u32;
    memset(Ptr<uint8_t>(p), 0, 80);
    Store32(p, kDeviceHost);
    Store32(p + 4, 1);
    Store64(p + 8, 20ull << 30);
    Store64(p + 16, 10ull << 30);
    Utf8ToUtf16Be("Hard Drive", p + 24, 28);
    Ret(ctx, kErrorSuccess);
}

// XamShowDeviceSelectorUI(user, content type, flags, min free bytes, device id*, XOVERLAPPED*): the host disk is always chosen.
PPC_FUNC(__imp__XamShowDeviceSelectorUI) {
    if (ctx.r7.u32) Store32(ctx.r7.u32, kDeviceHost);
    Ret(ctx, CompleteOverlapped(ctx.r8.u32, kErrorSuccess));
}

// XamContentCreateEnumerator(user, device id, content type, flags, items per call, buffer size*, handle*)
PPC_FUNC(__imp__XamContentCreateEnumerator) {
    const uint32_t items = ctx.r7.u32, type = ctx.r5.u32;
    if (ctx.r8.u32) Store32(ctx.r8.u32, items * kContentDataSize);
    std::lock_guard lock(g_enum_mutex);
    const uint32_t h = g_next_enum++;
    g_enumerators[h] = {ListPackages(type), 0, type};
    if (ctx.r9.u32) Store32(ctx.r9.u32, h);
    Ret(ctx, kErrorSuccess);
}

// XamEnumerate(handle, flags, buffer, buffer size, items returned*, XOVERLAPPED*)
PPC_FUNC(__imp__XamEnumerate) {
    std::lock_guard lock(g_enum_mutex);
    auto it = g_enumerators.find(ctx.r3.u32);
    if (it == g_enumerators.end()) { Ret(ctx, kErrorNoMoreFilesCode); return; }
    Enumerator& e = it->second;
    const uint32_t capacity = ctx.r6.u32 / kContentDataSize;
    uint32_t n = 0;
    while (e.next < e.entries.size() && n < capacity) {
        const uint32_t at = ctx.r5.u32 + n * kContentDataSize;
        const std::string& file = e.entries[e.next++];
        memset(Ptr<uint8_t>(at), 0, kContentDataSize);
        Store32(at, kDeviceHost);
        Store32(at + 4, e.type);
        std::string name = file;
        if (FILE* f = fopen((PackageDir(e.type, file) + "/.display_name").c_str(), "rb")) {
            char buf[256] = {};
            const size_t got = fread(buf, 1, sizeof(buf) - 1, f);
            fclose(f);
            if (got) name.assign(buf, got);
        }
        Utf8ToUtf16Be(name, at + 8, 128);
        strncpy(Ptr<char>(at + 264), file.c_str(), 41);
        ++n;
    }
    const uint32_t result = n ? kErrorSuccess : kErrorNoMoreFilesCode;
    if (ctx.r8.u32) {
        if (n && ctx.r7.u32) Store32(ctx.r7.u32, n);
        Ret(ctx, CompleteOverlapped(ctx.r8.u32, result, n));
        return;
    }
    if (ctx.r7.u32) Store32(ctx.r7.u32, n);
    Ret(ctx, result);
}

// XAM's apps answer requests sent with XMsgStartIORequest(Ex) and XMsgInProcessCall (app, message, buffer, buffer size). The title talks to
// two of them, with no Live account and no media player in the way, so every request succeeds without effect:
//  - 0xFB, XGI (the Live game interface): presence context 0xB0006, properties 0xB0007, achievements 0xB0008, sessions 0xB0010..0xB0071;
//  - 0xFA, XMP (the dashboard's music player): the title takes over playback control (0x7001A) and asks who has it (0x7001B), which
//    stores "nobody, not locked" in the two pointers of the request (offsets 4 and 8, big-endian pointers).
// Other apps do not exist here (ERROR_NOT_FOUND).
namespace {
constexpr uint32_t kAppXmp = 0xFA, kAppXgi = 0xFB, kErrorNotFound = 0x490;
uint32_t DispatchAppMessage(const char* api, uint32_t app, uint32_t message, uint32_t buffer, uint32_t size) {
    uint32_t result = kErrorSuccess;
    if (app == kAppXmp && message == 0x7001B && buffer) {
        if (const uint32_t controller = Load32(buffer + 4)) Store32(controller, 0);
        if (const uint32_t locked = Load32(buffer + 8)) Store32(locked, 0);
    } else if (app != kAppXmp && app != kAppXgi) {
        result = kErrorNotFound;
    }
    Log("%s app 0x%x message 0x%x buffer 0x%08x size %u -> %u\n", api, app, message, buffer, size, result);
    return result;
}
}  // namespace

// XMsgStartIORequest(app, message, XOVERLAPPED*, buffer, size): with an XOVERLAPPED the request completes at once and the call returns
// ERROR_IO_PENDING, as on the console.
PPC_FUNC(__imp__XMsgStartIORequest) {
    Ret(ctx, CompleteOverlapped(ctx.r5.u32, DispatchAppMessage("XMsgStartIORequest", ctx.r3.u32, ctx.r4.u32, ctx.r6.u32, ctx.r7.u32)));
}
// XMsgStartIORequestEx(app, message, XOVERLAPPED*, buffer, size, unknown*): the same, plus a pointer nothing here reads.
PPC_FUNC(__imp__XMsgStartIORequestEx) {
    Ret(ctx, CompleteOverlapped(ctx.r5.u32, DispatchAppMessage("XMsgStartIORequestEx", ctx.r3.u32, ctx.r4.u32, ctx.r6.u32, ctx.r7.u32)));
}
// XMsgInProcessCall(app, message, buffer, size): synchronous.
PPC_FUNC(__imp__XMsgInProcessCall) { Ret(ctx, DispatchAppMessage("XMsgInProcessCall", ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32)); }

// ---- system UI requests are ignored
#define IGNORE_UI(name) PPC_FUNC(__imp__##name) { Log("%s ignored (r3=%08x r4=%08x r5=%08x)\n", #name, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32); Ret(ctx, 0); }
IGNORE_UI(XamShowKeyboardUI)
IGNORE_UI(XamShowGamerCardUIForXUID)
IGNORE_UI(XamShowMarketplaceUI)
IGNORE_UI(XamShowMessageBoxUI)
IGNORE_UI(XamShowMessageBoxUIEx)
IGNORE_UI(XamShowDirtyDiscErrorUI)
IGNORE_UI(ExRegisterTitleTerminateNotification)
IGNORE_UI(XamTaskCloseHandle)

// ---- locale and hardware description
// The game picks its text language and sound files from XGetGameRegion alone: its string dictionary (sub_821C3480) keeps the
// Japanese text (index 0) only when the region is 257 (0x101) or 508 (0x1FC) and the English one (index 1) otherwise, and the
// sound code then asks for the `US_` file names. The Japan disc has Japanese text for everything but only part of the English
// text (the story events have it, the battle talk and the tutorials do not: empty balloons and windows), so the region of the
// disc is what must be reported. Both values can be set with --region and --language.
namespace tov { uint32_t g_game_region = 0x101, g_language = 2; }  // Japan; 2 = X_LANGUAGE_JAPANESE
PPC_FUNC(__imp__XGetLanguage) { Ret(ctx, tov::g_language); }
PPC_FUNC(__imp__XGetGameRegion) { Ret(ctx, tov::g_game_region); }
PPC_FUNC(__imp__XGetAVPack) { Ret(ctx, 6); }         // HDMI
// ExGetXConfigSetting(category, setting, buffer, buffer size, returned size*): zero-filled success, except the settings that
// choose language, region and video flags. Category 2 secured (AV region 2), 3 user (language 9, video flags 3).
PPC_FUNC(__imp__ExGetXConfigSetting) {
    if (ctx.r5.u32 && ctx.r6.u32) memset(Ptr<void>(ctx.r5.u32), 0, ctx.r6.u32);
    if (ctx.r6.u32 >= 4) {
        if (ctx.r3.u32 == 3 && ctx.r4.u32 == 9) Store32(ctx.r5.u32, tov::g_language);
        if (ctx.r3.u32 == 3 && ctx.r4.u32 == 3) Store32(ctx.r5.u32, 0x00040000);  // 16:9
        if (ctx.r3.u32 == 2 && ctx.r4.u32 == 2) Store32(ctx.r5.u32, 0x200);       // NTSC-J AV region
    }
    if (ctx.r7.u32) Store32(ctx.r7.u32, ctx.r6.u32);
    Ret(ctx, 0);
}

// XamGetExecutionId(XEX_EXECUTION_ID**): media id, version, base version, title id, platform, type, disc numbers
PPC_FUNC(__imp__XamGetExecutionId) {
    static uint32_t exec = 0;
    if (!exec) {
        exec = AllocVirtual(0x1000, 0x1000);
        Store32(exec + 0x00, 0x16198D2F);  // media id (x360-jp)
        Store32(exec + 0x04, 4);           // version
        Store32(exec + 0x08, 4);           // base version
        Store32(exec + 0x0C, 0x4E4D07E9);  // title id
        Ptr<uint8_t>(exec)[0x14] = 1;      // disc number
        Ptr<uint8_t>(exec)[0x15] = 1;      // number of discs
    }
    Store32(ctx.r3.u32, exec);
    Ret(ctx, 0);
}

PPC_FUNC(__imp__XamLoaderTerminateTitle) { fprintf(stderr, "[tov] XamLoaderTerminateTitle\n"); _exit(0); }
PPC_FUNC(__imp__XamLoaderLaunchTitle) { fprintf(stderr, "[tov] XamLoaderLaunchTitle\n"); _exit(0); }
PPC_FUNC(__imp__XexLoadImageHeaders) { Ret(ctx, 0xC0000034); }

// RtlNtStatusToDosError: only the codes the game is seen to use
PPC_FUNC(__imp__RtlNtStatusToDosError) {
    switch (ctx.r3.u32) {
        case 0: Ret(ctx, 0); break;
        case 0xC0000008: Ret(ctx, 6); break;      // invalid handle
        case 0xC0000034: case 0xC000000F: Ret(ctx, 2); break;  // file not found
        case 0xC0000011: Ret(ctx, 38); break;     // end of file
        default: Ret(ctx, 317);
    }
}

// RtlCompareStringN(string1, string2, length, case insensitive): -1, 0, 1 on single-byte text
PPC_FUNC(__imp__RtlCompareStringN) {
    const char* a = Ptr<char>(ctx.r3.u32);
    const char* b = Ptr<char>(ctx.r4.u32);
    const bool fold = ctx.r6.u32 != 0;
    int r = 0;
    for (uint32_t i = 0; i < ctx.r5.u32 && !r; ++i) {
        int x = (unsigned char)a[i], y = (unsigned char)b[i];
        if (fold) { x = tolower(x); y = tolower(y); }
        r = x < y ? -1 : (x > y ? 1 : 0);
    }
    Ret(ctx, uint32_t(r));
}

// ---- audio: contexts and render-driver clients are created and ignored (no sound yet)
// XMACreateContext(XMAPLAYBACK**): a block of the hardware context array (see xma.cpp)
PPC_FUNC(__imp__XMACreateContext) {
    const uint32_t block = tov::xma::AllocateContext();
    Store32(ctx.r3.u32, block);
    Ret(ctx, block ? 0 : 0x80070005);
}
PPC_FUNC(__imp__XMAReleaseContext) { tov::xma::ReleaseContext(ctx.r3.u32); }
// XAudioRegisterRenderDriverClient(&{callback, argument}, &handle): the console calls the guest callback whenever the audio
// hardware wants the next frame of 256 samples at 48 kHz (every 5.33 ms); the title's audio thread waits on it. There is no
// audio output yet, so frames are only paced.
PPC_FUNC(__imp__XAudioRegisterRenderDriverClient) {
    const uint32_t callback = Load32(ctx.r3.u32), argument = Load32(ctx.r3.u32 + 4);
    fprintf(stderr, "[tov] XAudioRegisterRenderDriverClient callback 0x%x argument 0x%x\n", callback, argument);
    static std::atomic<uint32_t> clients{0};
    const uint32_t index = clients.fetch_add(1);
    if (ctx.r4.u32) Store32(ctx.r4.u32, 0x41550000 | (index + 1));
    std::thread([callback, argument] {
        PPCFunc* fn = FunctionAt(callback);
        if (!fn) return;
        auto next = std::chrono::steady_clock::now();
        for (;;) {
            next += std::chrono::microseconds(5333);
            std::this_thread::sleep_until(next);
            CallGuest(fn, argument, 0, 4);
            static std::atomic<uint64_t> calls{0};
            if (++calls % 400 == 1) fprintf(stderr, "[tov] audio callback returned, call %llu\n", (unsigned long long)calls.load());
        }
    }).detach();
    Ret(ctx, 0);
}
PPC_FUNC(__imp__XAudioUnregisterRenderDriverClient) { Ret(ctx, 0); }
PPC_FUNC(__imp__XAudioSubmitRenderDriverFrame) {
    static std::atomic<uint64_t> frames{0}, loud{0};
    float peak = 0;
    for (int i = 0; i < 256 * 6; ++i) {
        const uint32_t raw = Load32(ctx.r4.u32 + 4 * i);
        float f;
        memcpy(&f, &raw, 4);
        peak = std::max(peak, std::fabs(f));
    }
    if (frames == 0) fprintf(stderr, "[tov] first XAudioSubmitRenderDriverFrame driver 0x%x samples 0x%x\n", ctx.r3.u32, ctx.r4.u32);
    if (peak > 0.0001f) loud++;
    tov::audio::SubmitFrame(ctx.r4.u32);
    if (++frames % 400 == 0) fprintf(stderr, "[tov] audio frames %llu, with sound %llu, last peak %g\n", (unsigned long long)frames.load(), (unsigned long long)loud.load(), peak);
    Ret(ctx, 0);
}
PPC_FUNC(__imp__XAudioGetVoiceCategoryVolume) { Ret(ctx, 0); }
PPC_FUNC(__imp__XAudioGetVoiceCategoryVolumeChangeMask) { Ret(ctx, 0); }
