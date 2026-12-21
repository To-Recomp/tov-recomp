// Memory, synchronisation and thread-local-storage imports of xboxkrnl. GPL v3, see ../../LICENSE.
#include <map>
#include <mutex>
#include <vector>
#include <cstdlib>

#include "guest.h"

namespace tov {
namespace {
constexpr uint32_t kStatusSuccess = 0;
constexpr uint32_t kStatusNoMemory = 0xC0000017;

inline void Ret(PPCContext& ctx, uint32_t v) { ctx.r3.u64 = v; }

// Critical sections: the guest structure is not used; a host recursive mutex is keyed by its guest address.
std::mutex g_cs_map_mutex;
std::map<uint32_t, std::recursive_mutex>& CsMap() {
    static std::map<uint32_t, std::recursive_mutex> m;
    return m;
}
std::recursive_mutex& Cs(uint32_t guest) {
    std::lock_guard<std::mutex> lock(g_cs_map_mutex);
    return CsMap()[guest];  // std::map nodes are stable
}

std::mutex g_tls_mutex;
uint32_t g_tls_slots = 0;
thread_local std::vector<uint32_t> t_tls;
}  // namespace
}  // namespace tov

using tov::Load32;
using tov::Ptr;
using tov::Ret;
using tov::Store32;

// NtAllocateVirtualMemory(PVOID* base, PSIZE_T size, ULONG type, ULONG protect)
PPC_FUNC(__imp__NtAllocateVirtualMemory) {
    const uint32_t base_ptr = ctx.r3.u32, size_ptr = ctx.r4.u32;
    uint32_t addr = Load32(base_ptr), size = Load32(size_ptr);
    if (addr == 0) addr = tov::AllocVirtual(size, ctx.r5.u32 & 0x00100000 ? 0x10000 : 0x10000);
    if (addr == 0) return Ret(ctx, tov::kStatusNoMemory);
    Store32(base_ptr, addr);
    Store32(size_ptr, (size + 0xFFF) & ~0xFFFu);
    tov::Log("NtAllocateVirtualMemory -> 0x%08x size 0x%x type 0x%x\n", addr, size, ctx.r5.u32);
    Ret(ctx, tov::kStatusSuccess);
}

// NtFreeVirtualMemory(PVOID* base, PSIZE_T size, ULONG type): MEM_RELEASE (0x8000) frees the block, decommit is ignored.
PPC_FUNC(__imp__NtFreeVirtualMemory) {
    if (ctx.r5.u32 & 0x8000) tov::FreeVirtual(Load32(ctx.r3.u32), Load32(ctx.r4.u32));
    Ret(ctx, tov::kStatusSuccess);
}

// KeGetCurrentProcessType: 1 = user process, 2 = system.
PPC_FUNC(__imp__KeGetCurrentProcessType) { Ret(ctx, 1); }

PPC_FUNC(__imp__XexCheckExecutablePrivilege) { Ret(ctx, 0); }

PPC_FUNC(__imp__HalReturnToFirmware) {
    fprintf(stderr, "[tov] HalReturnToFirmware(%u): the guest asked to leave\n", ctx.r3.u32);
    exit(3);
}

PPC_FUNC(__imp__RtlInitializeCriticalSection) { tov::Cs(ctx.r3.u32); Ret(ctx, 0); }
PPC_FUNC(__imp__RtlEnterCriticalSection) { tov::Cs(ctx.r3.u32).lock(); Ret(ctx, 0); }
PPC_FUNC(__imp__RtlLeaveCriticalSection) { tov::Cs(ctx.r3.u32).unlock(); Ret(ctx, 0); }
PPC_FUNC(__imp__RtlTryEnterCriticalSection) { Ret(ctx, tov::Cs(ctx.r3.u32).try_lock() ? 1 : 0); }

PPC_FUNC(__imp__KeTlsAlloc) {
    std::lock_guard<std::mutex> lock(tov::g_tls_mutex);
    Ret(ctx, tov::g_tls_slots++);
}
PPC_FUNC(__imp__KeTlsFree) { Ret(ctx, 1); }
PPC_FUNC(__imp__KeTlsGetValue) {
    const uint32_t i = ctx.r3.u32;
    Ret(ctx, i < tov::t_tls.size() ? tov::t_tls[i] : 0);
}
PPC_FUNC(__imp__KeTlsSetValue) {
    const uint32_t i = ctx.r3.u32;
    if (i >= tov::t_tls.size()) tov::t_tls.resize(i + 1);
    tov::t_tls[i] = ctx.r4.u32;
    Ret(ctx, 1);
}
