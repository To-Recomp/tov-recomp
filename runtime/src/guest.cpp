// Guest memory, image loading and guest-call plumbing. GPL v3, see ../../LICENSE.
#include <vector>
#include <thread>
#include <chrono>
#include <atomic>
#include "guest.h"

#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <sys/mman.h>
#include <unistd.h>

namespace tov {

uint8_t* g_base = nullptr;
bool g_log = false;

namespace {
constexpr uint64_t kSpace = 0x100000000ull;
constexpr uint32_t kPage = 0x1000;
std::mutex g_alloc_mutex;
uint32_t g_stack_next = 0x70000000;     // 0x70000000..0x7FFFFFFF: guest stacks and thread blocks
uint32_t g_physical_next = 0xA0000000;  // 0xA0000000..0xBFFFFFFF: physical allocations (GPU, audio)

uint32_t Bump(uint32_t& cursor, uint32_t limit, uint32_t size, uint32_t align) {
    std::lock_guard<std::mutex> lock(g_alloc_mutex);
    const uint32_t start = (cursor + align - 1) & ~(align - 1);
    const uint32_t end = start + ((size + kPage - 1) & ~(kPage - 1));
    if (end > limit || end < start) {
        Log("guest allocation of 0x%x bytes failed\n", size);
        return 0;
    }
    cursor = end;
    return start;  // pages are untouched mmap memory: zero filled
}
}  // namespace

void Log(const char* fmt, ...) {
    if (!g_log) return;
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
}

bool MapGuestMemory() {
    void* p = mmap(nullptr, kSpace, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
        perror("mmap of the 4 GiB guest space");
        return false;
    }
    g_base = static_cast<uint8_t*>(p);
    // The 512 MiB of physical memory is visible at 0xA0000000, 0xC0000000 and 0xE0000000 (cached / write-combined / uncached
    // views of the same pages): the game hands the GPU one view and reads or writes through another.
    constexpr uint64_t kPhysical = 0x20000000ull;
    const int fd = memfd_create("tov-physical", 0);
    if (fd < 0 || ftruncate(fd, kPhysical) != 0) {
        perror("physical memory backing");
        return false;
    }
    for (uint64_t view : {0xA0000000ull, 0xC0000000ull, 0xE0000000ull}) {
        if (mmap(g_base + view, kPhysical, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED) {
            perror("physical memory view");
            return false;
        }
    }
    close(fd);
    return true;
}

// Virtual heap 0x10000000..0x6FFFFFFF: first-fit over an address-ordered free map, coalesced on free.
std::map<uint32_t, uint32_t>& FreeMap() {  // start -> end
    static std::map<uint32_t, uint32_t> m{{0x10000000u, 0x70000000u}};
    return m;
}
std::map<uint32_t, uint32_t> g_allocs;  // start -> size (rounded)

uint32_t AllocVirtual(uint32_t size, uint32_t align) {
    const uint32_t rounded = (size + kPage - 1) & ~(kPage - 1);
    std::lock_guard<std::mutex> lock(g_alloc_mutex);
    auto& free = FreeMap();
    for (auto it = free.begin(); it != free.end(); ++it) {
        const uint32_t start = (it->first + align - 1) & ~(align - 1);
        if (start < it->first || start + rounded > it->second || start + rounded < start) continue;
        const uint32_t end = it->second, hole = it->first;
        free.erase(it);
        if (hole < start) free[hole] = start;
        if (start + rounded < end) free[start + rounded] = end;
        g_allocs[start] = rounded;
        return start;
    }
    Log("guest allocation of 0x%x bytes failed\n", size);
    return 0;
}

bool FreeVirtual(uint32_t addr, uint32_t size) {
    std::lock_guard<std::mutex> lock(g_alloc_mutex);
    auto a = g_allocs.find(addr);
    if (a == g_allocs.end()) return false;
    const uint32_t len = a->second;
    (void)size;
    g_allocs.erase(a);
    madvise(g_base + addr, len, MADV_DONTNEED);  // anonymous private pages read as zero afterwards
    auto& free = FreeMap();
    uint32_t start = addr, end = addr + len;
    auto next = free.lower_bound(start);
    if (next != free.end() && next->first == end) { end = next->second; next = free.erase(next); }
    if (next != free.begin()) {
        auto prev = std::prev(next);
        if (prev->second == start) { start = prev->first; free.erase(prev); }
    }
    free[start] = end;
    return true;
}
uint32_t AllocPhysical(uint32_t size, uint32_t align) { return Bump(g_physical_next, 0xC0000000u, size, align); }

bool LoadImage(const uint8_t* pe, size_t size) {
    if (size < PPC_IMAGE_SIZE) {
        fprintf(stderr, "PE is %zu bytes, the recompiled image needs %llu\n", size, (unsigned long long)PPC_IMAGE_SIZE);
        return false;
    }
    memcpy(g_base + PPC_IMAGE_BASE, pe, PPC_IMAGE_SIZE);
    auto* table = reinterpret_cast<PPCFunc**>(g_base + PPC_IMAGE_BASE + PPC_IMAGE_SIZE);
    size_t count = 0;
    for (const PPCFuncMapping* m = PPCFuncMappings; m->guest != 0; ++m, ++count)
        table[(m->guest - PPC_CODE_BASE) / 4] = m->host;  // byte offset (guest - code base) * 2, as PPC_LOOKUP_FUNC computes it
    Log("image loaded, %zu functions mapped\n", count);
    return true;
}

// KTHREAD+0x58 is a per-thread millisecond tick the guest spin-waits compare against their timeouts (the command-ring
// space wait flushes the ring after 5000 of them). The kernel advances it for every thread; one host thread does it here.
namespace {
std::mutex g_kthread_mutex;
std::vector<uint32_t> g_kthreads;

void RegisterKThread(uint32_t kthread) {
    static const bool started = [] {
        std::thread([] {
            const auto t0 = std::chrono::steady_clock::now();
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                const uint32_t ms = uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
                std::lock_guard<std::mutex> lock(g_kthread_mutex);
                for (uint32_t k : g_kthreads) Store32(k + 0x58, ms);
            }
        }).detach();
        return true;
    }();
    (void)started;
    std::lock_guard<std::mutex> lock(g_kthread_mutex);
    g_kthreads.push_back(kthread);
}
}  // namespace

namespace {
constexpr uint32_t kStackSize = 0x100000;
thread_local uint32_t t_stack = 0;  // one stack and thread block per host thread, reused by every call it makes
thread_local uint32_t t_pcr = 0;

// Creates the calling host thread's stack and thread block (PCR) on first use.
void EnsureThreadBlock() {
    if (t_pcr) return;
    t_stack = Bump(g_stack_next, 0x80000000u, kStackSize + 0x10000, 0x10000);
    const uint32_t pcr = t_stack + kStackSize;  // thread block above the stack: r13 points here
    t_pcr = pcr;
    // PCR+0x100 is the current KTHREAD; the guest reads the thread id at KTHREAD+0x14C (sub_82379DF0) to tell its threads apart.
    static std::atomic<uint32_t> next_thread_id{1};
    const uint32_t kthread = pcr + 0x1000;
    Store32(pcr + 0x100, kthread);
    Store32(kthread + 0x14C, next_thread_id++);
    RegisterKThread(kthread);
    Store32(pcr + 0x70, t_stack + kStackSize);  // stack base
    Store32(pcr + 0x74, t_stack);               // stack limit
}
}  // namespace

uint8_t* ThreadCpuByte() {
    EnsureThreadBlock();
    return Ptr<uint8_t>(t_pcr) + 268;  // processor number the thread runs on (PCR+0x10C)
}
void SetCurrentCpu(uint32_t cpu) { *ThreadCpuByte() = uint8_t(cpu); }

uint32_t RunInterrupt(PPCFunc* fn, uint32_t source, uint32_t user_data, uint32_t cpu) {
    static std::mutex per_cpu[8];
    std::lock_guard<std::mutex> lock(per_cpu[cpu & 7]);
    return CallGuest(fn, source, user_data, cpu);
}

uint32_t CallGuest(PPCFunc* fn, uint32_t r3, uint32_t r4, uint32_t cpu) {
    EnsureThreadBlock();
    const uint32_t stack = t_stack, pcr = t_pcr;
    if (cpu != kKeepCpu) Ptr<uint8_t>(pcr)[268] = uint8_t(cpu);
    PPCContext ctx{};
    ctx.r1.u64 = stack + kStackSize - 0x100;
    ctx.r13.u64 = pcr;
    ctx.r3.u64 = r3;
    ctx.r4.u64 = r4;
    ctx.fpscr.loadFromHost();
    fn(ctx, g_base);
    return ctx.r3.u32;
}

PPCFunc* FunctionAt(uint32_t target) {
    if (target >= PPC_CODE_BASE && target < PPC_CODE_BASE + PPC_CODE_SIZE && !(target & 3))
        return *reinterpret_cast<PPCFunc**>(g_base + PPC_IMAGE_BASE + PPC_IMAGE_SIZE + uint64_t(target - PPC_CODE_BASE) * 2);
    return nullptr;
}

void CallIndirect(PPCContext& ctx, uint8_t* base, uint32_t target) {
    PPCFunc* fn = FunctionAt(target);
    if (!fn) {
        fprintf(stderr, "[tov] indirect call to 0x%08x has no recompiled function (r3=0x%llx r4=0x%llx r1=0x%llx lr=0x%llx)\n",
                target, (unsigned long long)ctx.r3.u64, (unsigned long long)ctx.r4.u64, (unsigned long long)ctx.r1.u64,
                (unsigned long long)ctx.lr);
        _exit(4);
    }
    fn(ctx, base);
}

}  // namespace tov
