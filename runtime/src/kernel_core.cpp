// Memory, synchronisation and thread-local-storage imports of xboxkrnl. GPL v3, see ../../LICENSE.
#include <memory>
#include <vector>
#include <unistd.h>
#include "host.h"
#include <map>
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
std::map<uint32_t, std::unique_ptr<std::recursive_mutex>>& CsMap() {
    static std::map<uint32_t, std::unique_ptr<std::recursive_mutex>> m;
    return m;
}
std::recursive_mutex& Cs(uint32_t guest) {
    std::lock_guard<std::mutex> lock(g_cs_map_mutex);
    auto& slot = CsMap()[guest];
    if (!slot) slot = std::make_unique<std::recursive_mutex>();
    return *slot;
}
// RtlInitializeCriticalSection on an address that held a section: the guest freed the old one (possibly still locked,
// the structure is simply reused), so the new section starts unlocked. The old mutex stays alive for threads still in it.
void CsReset(uint32_t guest) {
    static std::vector<std::unique_ptr<std::recursive_mutex>> graveyard;
    std::lock_guard<std::mutex> lock(g_cs_map_mutex);
    auto& slot = CsMap()[guest];
    if (slot) graveyard.push_back(std::move(slot));
    slot = std::make_unique<std::recursive_mutex>();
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

PPC_FUNC(__imp__RtlInitializeCriticalSection) { tov::CsReset(ctx.r3.u32); Ret(ctx, 0); }
// Last acquirer of each critical section (guest address -> host thread id, call site), for contention diagnostics.
static std::mutex g_cs_owner_mutex;
static std::map<uint32_t, std::pair<pid_t, uint64_t>> g_cs_owner;
PPC_FUNC(__imp__RtlEnterCriticalSection) {
    auto& m = tov::Cs(ctx.r3.u32);
    if (!m.try_lock()) {
        // Wait in slices so a lock that never frees is reported with its last owner instead of hanging silently.
        for (int waited = 0;; ++waited) {
            if (m.try_lock()) break;
            usleep(1000);
            if (waited == 3000) {
                std::lock_guard<std::mutex> l(g_cs_owner_mutex);
                auto o = g_cs_owner[ctx.r3.u32];
                fprintf(stderr, "[tov] critical section 0x%08x held for 3 s: waiter tid %d lr 0x%llx, last owner tid %d lr 0x%llx\n", ctx.r3.u32,
                        int(tov::host::ThreadId()), (unsigned long long)ctx.lr, int(o.first), (unsigned long long)o.second);
            }
        }
    }
    { std::lock_guard<std::mutex> l(g_cs_owner_mutex); g_cs_owner[ctx.r3.u32] = {tov::host::ThreadId(), ctx.lr}; }
    Ret(ctx, 0);
}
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
