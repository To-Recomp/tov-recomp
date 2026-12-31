// Video (Vd*) imports: report a 1280x720 display and a trained GPU, and deliver the vertical-blank interrupt to the guest.
// No command processing or rendering yet (see docs/runtime.md). GPL v3, see ../../LICENSE.
#include <atomic>
#include <chrono>
#include <thread>

#include "gpu.h"
#include "gpu_state.h"
#include "guest.h"

using namespace tov;

static inline void Ret(PPCContext& ctx, uint32_t v) { ctx.r3.u64 = v; }
static void StoreF32(uint32_t g, float f) { uint32_t b; memcpy(&b, &f, 4); Store32(g, b); }

static uint32_t g_interrupt_callback = 0, g_interrupt_user = 0;
static std::atomic<bool> g_vblank_running{false};

// X_VIDEO_MODE: width, height, interlaced, widescreen, hi-def, refresh rate (float), standard, unknown...
PPC_FUNC(__imp__VdQueryVideoMode) {
    const uint32_t p = ctx.r3.u32;
    Store32(p + 0x00, 1280);
    Store32(p + 0x04, 720);
    Store32(p + 0x08, 0);  // not interlaced
    Store32(p + 0x0C, 1);  // widescreen
    Store32(p + 0x10, 1);  // hi-def
    StoreF32(p + 0x14, 60.0f);
    Store32(p + 0x18, 1);
    Store32(p + 0x1C, 0);
    Store32(p + 0x20, 0);
}
PPC_FUNC(__imp__VdQueryVideoFlags) { Ret(ctx, 0x7); }
PPC_FUNC(__imp__XGetVideoMode) {
    PPCContext c = ctx;
    __imp__VdQueryVideoMode(c, base);
}
PPC_FUNC(__imp__VdGetCurrentDisplayInformation) {
    const uint32_t p = ctx.r3.u32;
    Store32(p + 0x00, 0);
    Store32(p + 0x10, 1280);
    Store32(p + 0x14, 720);
}
PPC_FUNC(__imp__VdGetCurrentDisplayGamma) {
    if (ctx.r3.u32) Store32(ctx.r3.u32, 2);
    if (ctx.r4.u32) StoreF32(ctx.r4.u32, 2.2222f);
}
PPC_FUNC(__imp__VdIsHSIOTrainingSucceeded) { Ret(ctx, 1); }
PPC_FUNC(__imp__VdInitializeEngines) { Ret(ctx, 1); }
PPC_FUNC(__imp__VdShutdownEngines) {}
PPC_FUNC(__imp__VdRetrainEDRAM) { Ret(ctx, 0); }
PPC_FUNC(__imp__VdRetrainEDRAMWorker) { Ret(ctx, 0); }
PPC_FUNC(__imp__VdEnableDisableClockGating) {}
PPC_FUNC(__imp__VdSetDisplayMode) { Ret(ctx, 0); }
PPC_FUNC(__imp__VdPersistDisplay) { Ret(ctx, 0); }
PPC_FUNC(__imp__VdInitializeScalerCommandBuffer) { Ret(ctx, 0); }
PPC_FUNC(__imp__VdSetSystemCommandBufferGpuIdentifierAddress) {}
// Ordinal 0x1DF, named KiApcNormalRoutineNop in the export tables, sits among the Vd* exports. The title calls it once, while it
// initialises the graphics device (sub_820B1580's caller, right after VdSetSystemCommandBufferGpuIdentifierAddress), with the address of a
// 19-dword PM4 ME_INIT packet it has just built on its stack and the dword count; it ignores the result and writes the same packet to
// the ring itself. The command processor here takes nothing from ME_INIT, so there is nothing to do.
PPC_FUNC(__imp__KiApcNormalRoutineNop) {
    Log("ordinal 0x1DF (KiApcNormalRoutineNop) packet 0x%08x dwords %u: ignored\n", ctx.r3.u32, ctx.r4.u32);
    Ret(ctx, 0);
}
PPC_FUNC(__imp__VdInitializeRingBuffer) {
    Log("VdInitializeRingBuffer base 0x%08x log2size %u\n", ctx.r3.u32, ctx.r4.u32);
    gpu::InitializeRingBuffer(0xA0000000u | (ctx.r3.u32 & 0x1FFFFFFF), ctx.r4.u32);
}
PPC_FUNC(__imp__VdEnableRingBufferRPtrWriteBack) {
    Log("VdEnableRingBufferRPtrWriteBack 0x%08x\n", ctx.r3.u32);
    gpu::EnableWriteBack(0xA0000000u | (ctx.r3.u32 & 0x1FFFFFFF));
    gpu::Start();
}
PPC_FUNC(__imp__VdCallGraphicsNotificationRoutines) {}
// VdSwap(cmd_buffer, fetch_ptr, unk, frontbuffer_ptr, format_ptr, colorspace_ptr, width_ptr, height_ptr):
// the kernel fills the 64 reserved dwords at cmd_buffer with a XE_SWAP packet that the command processor executes.
// VdGetSystemCommandBuffer(out pointer, out cookie): the title only stores the two values; nothing reads the buffer.
PPC_FUNC(__imp__VdGetSystemCommandBuffer) {
    Store32(ctx.r3.u32, 0xBEEF0000u);
    Store32(ctx.r4.u32, 0xBEEF0001u);
}
PPC_FUNC(__imp__VdSwap) {
    // r3 buffer in the ring, r4 front buffer texture fetch constant (6 dwords), r8 pointer to its address, r9 format,
    // r10 color space, then width and height pointers on the stack.
    const uint32_t buf = ctx.r3.u32, fetch = ctx.r4.u32;
    uint32_t dw[6];
    for (int i = 0; i < 6; ++i) dw[i] = Load32(fetch + 4 * i);
    const uint32_t width = (dw[2] & 0x1FFF) + 1, height = ((dw[2] >> 13) & 0x1FFF) + 1;  // texture fetch size_2d
    const uint32_t front_phys = (dw[1] & 0xFFFFF000u) & 0x1FFFFFFFu;
    dw[1] = (dw[1] & 0xFFFu) | front_phys;
    uint32_t n = 0;
    Store32(buf + 4 * n++, (5u << 16) | xe::gpu::XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0);  // type 0, 6 registers
    for (int i = 0; i < 6; ++i) Store32(buf + 4 * n++, dw[i]);
    Store32(buf + 4 * n++, 0xC0000000u | (3u << 16) | (0x64u << 8));  // type 3, 4 body dwords, XE_SWAP
    Store32(buf + 4 * n++, 0x53574150u);                               // 'SWAP'
    Store32(buf + 4 * n++, front_phys);
    Store32(buf + 4 * n++, width);
    Store32(buf + 4 * n++, height);
    for (; n < 64; ++n) Store32(buf + 4 * n, 0x80000000u);  // type-2 NOPs
}

// VdSetGraphicsInterruptCallback(callback, user data): starts a 60 Hz vertical-blank source.
PPC_FUNC(__imp__VdSetGraphicsInterruptCallback) {
    g_interrupt_callback = ctx.r3.u32;
    g_interrupt_user = ctx.r4.u32;
    gpu::SetInterruptCallback(g_interrupt_callback, g_interrupt_user);
    if (g_vblank_running.exchange(true)) return;
    std::thread([] {
        PPCFunc* fn = FunctionAt(g_interrupt_callback);
        if (!fn) return;
        // Absolute deadlines: a relative sleep adds its overshoot (about 1 ms on Windows) to every period, which made the
        // game run at 56 Hz. After a long stall the schedule restarts instead of firing the missed blanks in a burst.
        auto next = std::chrono::steady_clock::now();
        for (;;) {
            next += std::chrono::microseconds(16667);
            std::this_thread::sleep_until(next);
            if (const auto now = std::chrono::steady_clock::now(); now - next > std::chrono::milliseconds(100)) next = now;
            RunInterrupt(fn, 0, g_interrupt_user, 2);  // source 0 = vertical blank, delivered on CPU 2 like the console does
            NotifyProgress();
        }
    }).detach();
}
