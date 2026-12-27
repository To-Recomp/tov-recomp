// Strings, formatting, physical memory, pools, IRQL and XAM stubs of the Xbox 360 kernel. GPL v3, see ../../LICENSE.
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unistd.h>
#include "host.h"

#include "format.h"
#include "guest.h"

using namespace tov;

static inline void Ret(PPCContext& ctx, uint32_t v) { ctx.r3.u64 = v; }

// ---- formatted output: guest buffers are written byte for byte, results are the produced length
static void WriteOut(PPCContext& ctx, uint32_t dst, size_t limit, const std::string& s, bool counted) {
    size_t n = s.size();
    if (counted) {
        if (limit == 0) return Ret(ctx, 0);
        n = std::min(n, limit);
    }
    memcpy(Ptr<char>(dst), s.data(), n);
    if (!counted || n < limit) Ptr<char>(dst)[n] = 0;
    Ret(ctx, uint32_t(s.size()));
}
PPC_FUNC(__imp__sprintf) { auto a = FromRegisters(ctx, 2); WriteOut(ctx, ctx.r3.u32, 0, Format(ctx.r4.u32, a), false); }
PPC_FUNC(__imp___snprintf) { auto a = FromRegisters(ctx, 3); WriteOut(ctx, ctx.r3.u32, ctx.r4.u32, Format(ctx.r5.u32, a), true); }
PPC_FUNC(__imp__vsprintf) { auto a = FromVaList(ctx.r5.u32); WriteOut(ctx, ctx.r3.u32, 0, Format(ctx.r4.u32, a), false); }
PPC_FUNC(__imp___vsnprintf) { auto a = FromVaList(ctx.r6.u32); WriteOut(ctx, ctx.r3.u32, ctx.r4.u32, Format(ctx.r5.u32, a), true); }
PPC_FUNC(__imp__DbgPrint) {
    auto a = FromRegisters(ctx, 1);
    if (g_log) fprintf(stderr, "[guest] %s", Format(ctx.r3.u32, a).c_str());
    Ret(ctx, 0);
}

// ---- strings: ANSI_STRING / UNICODE_STRING are { u16 length, u16 maximum, u32 buffer }
PPC_FUNC(__imp__RtlInitAnsiString) {
    const uint32_t dst = ctx.r3.u32, src = ctx.r4.u32;
    uint16_t len = 0;
    if (src) while (Ptr<char>(src)[len]) ++len;
    Store16(dst, len);
    Store16(dst + 2, src ? len + 1 : 0);
    Store32(dst + 4, src);
}
PPC_FUNC(__imp__RtlInitUnicodeString) {
    const uint32_t dst = ctx.r3.u32, src = ctx.r4.u32;
    uint16_t len = 0;
    if (src) while (Ptr<uint16_t>(src)[len]) ++len;
    Store16(dst, len * 2);
    Store16(dst + 2, src ? (len + 1) * 2 : 0);
    Store32(dst + 4, src);
}
PPC_FUNC(__imp__RtlFreeAnsiString) {}
PPC_FUNC(__imp__RtlUpcaseUnicodeChar) {
    const uint32_t c = ctx.r3.u32 & 0xFFFF;
    Ret(ctx, (c >= 'a' && c <= 'z') ? c - 32 : c);
}
// RtlFillMemoryUlong(dest, length, pattern): 32-bit big-endian pattern
PPC_FUNC(__imp__RtlFillMemoryUlong) {
    for (uint32_t i = 0; i + 4 <= ctx.r4.u32; i += 4) Store32(ctx.r3.u32 + i, ctx.r5.u32);
}

// ---- memory
// Small allocations come from 16 MiB guest chunks, never freed (ExFreePool is a no-op).
static std::mutex g_pool_mutex;
static uint32_t g_pool_cursor = 0, g_pool_end = 0;
static uint32_t PoolAlloc(uint32_t size) {
    std::lock_guard<std::mutex> lock(g_pool_mutex);
    size = (size + 0x1F) & ~0x1Fu;
    if (g_pool_cursor + size > g_pool_end) {
        const uint32_t chunk = std::max<uint32_t>(0x1000000, (size + 0xFFFF) & ~0xFFFFu);
        g_pool_cursor = AllocVirtual(chunk, 0x10000);
        g_pool_end = g_pool_cursor + chunk;
        if (!g_pool_cursor) return 0;
    }
    const uint32_t r = g_pool_cursor;
    g_pool_cursor += size;
    return r;
}
// ExAllocatePoolTypeWithTag(size, tag, pool type) and ExAllocatePool(size)
PPC_FUNC(__imp__ExAllocatePoolTypeWithTag) { Ret(ctx, PoolAlloc(ctx.r3.u32)); }
PPC_FUNC(__imp__ExAllocatePool) { Ret(ctx, PoolAlloc(ctx.r3.u32)); }
PPC_FUNC(__imp__ExFreePool) {}

// MmAllocatePhysicalMemoryEx(type, size, protect, min address, max address, alignment)
PPC_FUNC(__imp__MmAllocatePhysicalMemoryEx) {
    const uint32_t align = ctx.r8.u32 > 0x1000 ? ctx.r8.u32 : 0x1000;
    Ret(ctx, AllocPhysical(ctx.r4.u32, align));
}
PPC_FUNC(__imp__MmFreePhysicalMemory) {}
PPC_FUNC(__imp__MmGetPhysicalAddress) { Ret(ctx, ctx.r3.u32 & 0x1FFFFFFF); }
PPC_FUNC(__imp__MmQueryAddressProtect) { Ret(ctx, 4); }  // PAGE_READWRITE
// MmQueryStatistics(MM_STATISTICS*): length, then page counts of a 512 MiB console (4 KiB pages). The title sees 256 MiB
// available; the game compares that figure with the size of whole-file reads before allocating their buffer.
PPC_FUNC(__imp__MmQueryStatistics) {
    const uint32_t p = ctx.r3.u32;
    Store32(p + 4, 0x20000);   // total physical pages
    Store32(p + 8, 0x2000);    // kernel pages
    Store32(p + 12, 0x10000);  // title available pages
    Store32(p + 16, 0x1E000);  // title total pages
    Store32(p + 20, 0xE000);   // title pages in use
    Ret(ctx, 0);
}

// ---- IRQL and critical regions are meaningless on the host; spin locks are not: the title protects state shared with its interrupt
// handlers (the graphics interrupt runs on the command processor and vertical blank threads) with them, so a lock is a real one,
// keyed by the guest address of the KSPIN_LOCK. Acquiring spins; the owner is kept to report a lock that never frees.
namespace {
std::mutex g_spin_map_mutex;
std::atomic<uint32_t>& SpinOwner(uint32_t guest) {
    static std::map<uint32_t, std::unique_ptr<std::atomic<uint32_t>>> locks;
    std::lock_guard<std::mutex> lock(g_spin_map_mutex);
    auto& slot = locks[guest];
    if (!slot) slot = std::make_unique<std::atomic<uint32_t>>(0);
    return *slot;
}
void SpinAcquire(uint32_t guest, uint64_t lr) {
    std::atomic<uint32_t>& owner = SpinOwner(guest);
    const uint32_t me = uint32_t(tov::host::ThreadId());
    uint32_t expected = 0;
    const auto start = std::chrono::steady_clock::now();
    bool reported = false;
    for (uint32_t spins = 0; !owner.compare_exchange_weak(expected, me, std::memory_order_acquire); ++spins, expected = 0) {
        if (spins < 64) continue;
        std::this_thread::yield();
        if (!reported && (spins & 0xFFF) == 0 && std::chrono::steady_clock::now() - start > std::chrono::seconds(3)) {
            reported = true;
            fprintf(stderr, "[tov] spin lock 0x%08x held for 3 s by tid %u: waiter tid %u lr 0x%llx\n", guest, owner.load(), me, (unsigned long long)lr);
        }
    }
}
void SpinRelease(uint32_t guest) { SpinOwner(guest).store(0, std::memory_order_release); }
}  // namespace
PPC_FUNC(__imp__KfAcquireSpinLock) { SpinAcquire(ctx.r3.u32, ctx.lr); Ret(ctx, 0); }
PPC_FUNC(__imp__KfReleaseSpinLock) { SpinRelease(ctx.r3.u32); }
PPC_FUNC(__imp__KeAcquireSpinLockAtRaisedIrql) { SpinAcquire(ctx.r3.u32, ctx.lr); Ret(ctx, 0); }
PPC_FUNC(__imp__KeReleaseSpinLockFromRaisedIrql) { SpinRelease(ctx.r3.u32); }
PPC_FUNC(__imp__KeRaiseIrqlToDpcLevel) { Ret(ctx, 0); }
PPC_FUNC(__imp__KfLowerIrql) {}
PPC_FUNC(__imp__KeEnterCriticalRegion) {}
PPC_FUNC(__imp__KeLeaveCriticalRegion) {}

// ---- fatal paths: say what the guest asked for and stop
PPC_FUNC(__imp__RtlRaiseException) {
    fprintf(stderr, "[tov] RtlRaiseException: code 0x%08x\n", Load32(ctx.r3.u32));
    _exit(5);
}
PPC_FUNC(__imp__KeBugCheck) { fprintf(stderr, "[tov] KeBugCheck 0x%x\n", ctx.r3.u32); _exit(5); }
PPC_FUNC(__imp__KeBugCheckEx) { fprintf(stderr, "[tov] KeBugCheckEx 0x%x\n", ctx.r3.u32); _exit(5); }

// ---- XAM: no user, no notifications, no controllers yet
PPC_FUNC(__imp__XamGetSystemVersion) { Ret(ctx, 0); }
PPC_FUNC(__imp__NetDll_WSAStartup) { Ret(ctx, 0); }
PPC_FUNC(__imp__XamNotifyCreateListener) { Ret(ctx, 0x7000); }
PPC_FUNC(__imp__XNotifyGetNext) { Ret(ctx, 0); }
PPC_FUNC(__imp__XamTaskShouldExit) { Ret(ctx, 0); }
PPC_FUNC(__imp__XexGetModuleHandle) { Ret(ctx, 0); }
PPC_FUNC(__imp__XexGetProcedureAddress) { Ret(ctx, 1); }  // STATUS: not found
