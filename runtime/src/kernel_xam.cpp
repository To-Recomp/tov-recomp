// XAM (user, content, locale, loader) and a few xboxkrnl/Xex imports with no real backend yet: they report "no user, no
// device, English/Japanese console" so the game continues. GPL v3, see ../../LICENSE.
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <thread>
#include <cstring>
#include <unistd.h>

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

// ---- content (saves, DLC): no storage device
PPC_FUNC(__imp__XamContentCreateEx) { Ret(ctx, kErrorDeviceNotConnected); }
PPC_FUNC(__imp__XamContentClose) { Ret(ctx, 0); }
PPC_FUNC(__imp__XamContentCreateEnumerator) { Ret(ctx, kErrorDeviceNotConnected); }
PPC_FUNC(__imp__XamContentGetDeviceState) { Ret(ctx, kErrorDeviceNotConnected); }
PPC_FUNC(__imp__XamContentGetDeviceData) { Ret(ctx, kErrorDeviceNotConnected); }
PPC_FUNC(__imp__XamEnumerate) { Ret(ctx, kErrorNoMoreFiles); }

// ---- system UI requests are ignored
#define IGNORE_UI(name) PPC_FUNC(__imp__##name) { Ret(ctx, 0); }
IGNORE_UI(XamShowKeyboardUI)
IGNORE_UI(XamShowGamerCardUIForXUID)
IGNORE_UI(XamShowMarketplaceUI)
IGNORE_UI(XamShowDeviceSelectorUI)
IGNORE_UI(XamShowMessageBoxUI)
IGNORE_UI(XamShowMessageBoxUIEx)
IGNORE_UI(XamShowDirtyDiscErrorUI)
IGNORE_UI(ExRegisterTitleTerminateNotification)
IGNORE_UI(XamTaskCloseHandle)

// ---- locale and hardware description
PPC_FUNC(__imp__XGetLanguage) { Ret(ctx, 2); }       // X_LANGUAGE_JAPANESE
PPC_FUNC(__imp__XGetGameRegion) { Ret(ctx, 0x40); }  // [INFERENCE] the Japan region flag; not read from the XEX header
PPC_FUNC(__imp__XGetAVPack) { Ret(ctx, 6); }         // HDMI
// ExGetXConfigSetting(category, setting, buffer, buffer size, returned size*): zero-filled success
PPC_FUNC(__imp__ExGetXConfigSetting) {
    if (ctx.r5.u32 && ctx.r6.u32) memset(Ptr<void>(ctx.r5.u32), 0, ctx.r6.u32);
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
PPC_FUNC(__imp__XMACreateContext) { Store32(ctx.r3.u32, AllocVirtual(0x1000, 0x1000)); Ret(ctx, 0); }
PPC_FUNC(__imp__XMAReleaseContext) {}
// XAudioRegisterRenderDriverClient(&{callback, argument}, &handle): the console calls the guest callback whenever the audio
// hardware wants the next frame of 256 samples at 48 kHz (every 5.33 ms); the title's audio thread waits on it. There is no
// audio output yet, so frames are only paced.
PPC_FUNC(__imp__XAudioRegisterRenderDriverClient) {
    const uint32_t callback = Load32(ctx.r3.u32), argument = Load32(ctx.r3.u32 + 4);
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
        }
    }).detach();
    Ret(ctx, 0);
}
PPC_FUNC(__imp__XAudioUnregisterRenderDriverClient) { Ret(ctx, 0); }
PPC_FUNC(__imp__XAudioSubmitRenderDriverFrame) { Ret(ctx, 0); }
PPC_FUNC(__imp__XAudioGetVoiceCategoryVolume) { Ret(ctx, 0); }
PPC_FUNC(__imp__XAudioGetVoiceCategoryVolumeChangeMask) { Ret(ctx, 0); }
