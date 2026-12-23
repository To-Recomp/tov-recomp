// Handles, events, semaphores, threads and waits of xboxkrnl. GPL v3, see ../../LICENSE.
#include <chrono>
#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unistd.h>
#include <vector>

#include "guest.h"

namespace tov {
namespace {

constexpr uint32_t kStatusSuccess = 0, kStatusTimeout = 0x102, kStatusInvalidHandle = 0xC0000008;

struct KObject {
    enum Kind { Event, Semaphore, Thread } kind;
    std::mutex m;
    std::condition_variable cv;
    bool manual_reset = false, signaled = false;   // events
    int32_t count = 0, max = 0x7FFFFFFF;           // semaphores
    bool finished = false;                         // threads
    uint32_t exit_code = 0;
    bool suspended = false;
    uint32_t cpu = 0;                              // processor number the thread reports
    std::atomic<uint8_t*> cpu_byte{nullptr};       // where the running thread keeps it
    std::thread host;
    // guest address of the object header handed out by ObReferenceObjectByHandle (0 = none)
    uint32_t guest_object = 0;
};

// The waits that are blocking right now, for the stall report (TOV_GPU_STALL_SECONDS): what the thread waits on and from which guest address.
struct BlockedWait { uint32_t what, lr; const char* api; std::chrono::steady_clock::time_point since; };
std::mutex g_blocked_mutex;
std::map<std::thread::id, BlockedWait> g_blocked;
struct BlockedScope {
    BlockedScope(uint32_t what, uint32_t lr, const char* api) {
        std::lock_guard<std::mutex> lock(g_blocked_mutex);
        g_blocked[std::this_thread::get_id()] = {what, lr, api, std::chrono::steady_clock::now()};
    }
    ~BlockedScope() {
        std::lock_guard<std::mutex> lock(g_blocked_mutex);
        g_blocked.erase(std::this_thread::get_id());
    }
};

std::mutex g_table_mutex;
std::map<uint32_t, std::shared_ptr<KObject>> g_handles;
std::map<uint32_t, uint32_t> g_guest_objects;  // guest object header -> handle
uint32_t g_next_handle = 0x100;

uint32_t NewHandle(std::shared_ptr<KObject> o) {
    std::lock_guard<std::mutex> lock(g_table_mutex);
    const uint32_t h = g_next_handle;
    g_next_handle += 4;
    g_handles[h] = std::move(o);
    return h;
}

std::shared_ptr<KObject> Find(uint32_t handle) {
    std::lock_guard<std::mutex> lock(g_table_mutex);
    auto it = g_handles.find(handle);
    return it == g_handles.end() ? nullptr : it->second;
}

// Wait on one object. timeout_ptr is a guest LARGE_INTEGER: 0 = infinite, negative = relative, in 100 ns units.
uint32_t Wait(KObject& o, uint32_t timeout_ptr) {
    std::unique_lock<std::mutex> lock(o.m);
    auto ready = [&] {
        switch (o.kind) {
            case KObject::Event: return o.signaled;
            case KObject::Semaphore: return o.count > 0;
            case KObject::Thread: return o.finished;
        }
        return true;
    };
    if (timeout_ptr == 0) {
        o.cv.wait(lock, ready);
    } else {
        const int64_t t = static_cast<int64_t>(Load64(timeout_ptr));
        const auto dur = std::chrono::nanoseconds(t < 0 ? -t * 100 : 0);
        if (!o.cv.wait_for(lock, dur, ready)) return kStatusTimeout;
    }
    if (o.kind == KObject::Event && !o.manual_reset) o.signaled = false;
    if (o.kind == KObject::Semaphore) --o.count;
    return kStatusSuccess;
}

// Dispatcher objects initialised by guest code (KEVENT/KSEMAPHORE inline initialisation): the guest memory is the state,
// one global mutex and condition variable order all access. Types: 0 notification event, 1 synchronisation event, 5 semaphore.
std::mutex g_disp_mutex;
std::condition_variable g_disp_cv;

bool IsHandleObject(uint32_t addr) {
    std::lock_guard<std::mutex> lock(g_table_mutex);
    return g_guest_objects.count(addr) != 0;
}

int32_t Signal(uint32_t addr) { return static_cast<int32_t>(Load32(addr + 4)); }

// Consumes one signal if the object is signalled; caller holds g_disp_mutex.
bool TryAcquire(uint32_t addr) {
    if (Signal(addr) <= 0) return false;
    const uint8_t type = Ptr<uint8_t>(addr)[0];
    if (type == 1) Store32(addr + 4, 0);
    else if (type == 5) Store32(addr + 4, Signal(addr) - 1);
    return true;
}

uint32_t WaitDispatcher(uint32_t addr, uint32_t timeout_ptr) {
    std::unique_lock<std::mutex> lock(g_disp_mutex);
    if (timeout_ptr == 0) {
        g_disp_cv.wait(lock, [&] { return TryAcquire(addr); });
        return kStatusSuccess;
    }
    const int64_t t = static_cast<int64_t>(Load64(timeout_ptr));
    const auto dur = std::chrono::nanoseconds(t < 0 ? -t * 100 : 0);
    return g_disp_cv.wait_for(lock, dur, [&] { return TryAcquire(addr); }) ? kStatusSuccess : kStatusTimeout;
}

uint32_t GuestObjectFor(uint32_t handle) {
    std::lock_guard<std::mutex> lock(g_table_mutex);
    auto it = g_handles.find(handle);
    if (it == g_handles.end()) return 0;
    if (!it->second->guest_object) {
        it->second->guest_object = AllocVirtual(0x1000, 0x1000);  // header page: first dword holds the handle
        Store32(it->second->guest_object, handle);
        g_guest_objects[it->second->guest_object] = handle;
    }
    return it->second->guest_object;
}

}  // namespace
}  // namespace tov

using tov::Find;
using tov::KObject;
using tov::Load32;
using tov::Ptr;
using tov::NewHandle;
using tov::Store32;

static inline void Ret(PPCContext& ctx, uint32_t v) { ctx.r3.u64 = v; }

// NtCreateEvent(HANDLE*, attributes, type (0 = manual reset, 1 = auto reset), initial state)
PPC_FUNC(__imp__NtCreateEvent) {
    auto o = std::make_shared<KObject>();
    o->kind = KObject::Event;
    o->manual_reset = ctx.r5.u32 == 0;
    o->signaled = ctx.r6.u32 != 0;
    const uint32_t h = NewHandle(o);
    tov::Log("NtCreateEvent -> 0x%x manual=%d lr 0x%llx\n", h, o->manual_reset, (unsigned long long)ctx.lr);
    Store32(ctx.r3.u32, h);
    Ret(ctx, tov::kStatusSuccess);
}

namespace tov {
void SignalEventHandle(uint32_t handle) {
    auto o = Find(handle);
    if (!o) return;
    { std::lock_guard<std::mutex> lock(o->m); o->signaled = true; }
    o->cv.notify_all();
}
}  // namespace tov

PPC_FUNC(__imp__NtSetEvent) {
    tov::Log("NtSetEvent 0x%x lr 0x%llx\n", ctx.r3.u32, (unsigned long long)ctx.lr);
    auto o = Find(ctx.r3.u32);
    if (!o) return Ret(ctx, tov::kStatusInvalidHandle);
    {
        std::lock_guard<std::mutex> lock(o->m);
        if (ctx.r4.u32) Store32(ctx.r4.u32, o->signaled);
        o->signaled = true;
    }
    o->cv.notify_all();
    Ret(ctx, tov::kStatusSuccess);
}

// KeSetEvent / KeResetEvent take the object header returned by ObReferenceObjectByHandle.
static std::shared_ptr<KObject> FromGuestObject(uint32_t addr) {
    return addr ? Find(Load32(addr)) : nullptr;
}
PPC_FUNC(__imp__KeSetEvent) {
    tov::Log("KeSetEvent 0x%x lr 0x%llx\n", ctx.r3.u32, (unsigned long long)ctx.lr);
    if (!tov::IsHandleObject(ctx.r3.u32)) {
        std::lock_guard<std::mutex> lock(tov::g_disp_mutex);
        const int32_t previous = tov::Signal(ctx.r3.u32);
        Store32(ctx.r3.u32 + 4, 1);
        tov::g_disp_cv.notify_all();
        return Ret(ctx, uint32_t(previous));
    }
    auto o = FromGuestObject(ctx.r3.u32);
    if (o) {
        { std::lock_guard<std::mutex> lock(o->m); o->signaled = true; }
        o->cv.notify_all();
    }
    Ret(ctx, 0);
}
PPC_FUNC(__imp__KeResetEvent) {
    if (!tov::IsHandleObject(ctx.r3.u32)) {
        std::lock_guard<std::mutex> lock(tov::g_disp_mutex);
        const int32_t previous = tov::Signal(ctx.r3.u32);
        Store32(ctx.r3.u32 + 4, 0);
        return Ret(ctx, uint32_t(previous));
    }
    auto o = FromGuestObject(ctx.r3.u32);
    if (o) { std::lock_guard<std::mutex> lock(o->m); o->signaled = false; }
    Ret(ctx, 0);
}

// NtCreateSemaphore(HANDLE*, attributes, initial, maximum)
PPC_FUNC(__imp__NtCreateSemaphore) {
    auto o = std::make_shared<KObject>();
    o->kind = KObject::Semaphore;
    o->count = static_cast<int32_t>(ctx.r5.u32);
    o->max = static_cast<int32_t>(ctx.r6.u32);
    const uint32_t h = NewHandle(o);
    tov::Log("NtCreateSemaphore -> 0x%x lr 0x%llx\n", h, (unsigned long long)ctx.lr);
    Store32(ctx.r3.u32, h);
    Ret(ctx, tov::kStatusSuccess);
}

// NtReleaseSemaphore(handle, count, previous count*)
PPC_FUNC(__imp__NtReleaseSemaphore) {
    tov::Log("NtReleaseSemaphore 0x%x count %u lr 0x%llx\n", ctx.r3.u32, ctx.r4.u32, (unsigned long long)ctx.lr);
    auto o = Find(ctx.r3.u32);
    if (!o) return Ret(ctx, tov::kStatusInvalidHandle);
    {
        std::lock_guard<std::mutex> lock(o->m);
        if (ctx.r5.u32) Store32(ctx.r5.u32, o->count);
        o->count += static_cast<int32_t>(ctx.r4.u32);
    }
    o->cv.notify_all();
    Ret(ctx, tov::kStatusSuccess);
}

bool CloseFileHandle(uint32_t handle);
PPC_FUNC(__imp__NtClose) {
    tov::Log("NtClose 0x%x\n", ctx.r3.u32);
    if (CloseFileHandle(ctx.r3.u32)) return Ret(ctx, tov::kStatusSuccess);
    std::lock_guard<std::mutex> lock(tov::g_table_mutex);
    auto it = tov::g_handles.find(ctx.r3.u32);
    if (it != tov::g_handles.end()) {
        if (it->second->kind == KObject::Thread && it->second->host.joinable()) it->second->host.detach();
        tov::g_handles.erase(it);
    }
    Ret(ctx, tov::kStatusSuccess);
}

// NtWaitForSingleObjectEx(handle, wait mode, alertable, timeout*)
PPC_FUNC(__imp__NtWaitForSingleObjectEx) {
    auto o = Find(ctx.r3.u32);
    if (!o) return Ret(ctx, tov::kStatusInvalidHandle);
    tov::Log("NtWait 0x%x timeout=%u lr 0x%llx\n", ctx.r3.u32, ctx.r6.u32, (unsigned long long)ctx.lr);
    tov::BlockedScope blocked(ctx.r3.u32, uint32_t(ctx.lr), ctx.r6.u32 ? "NtWait (timed)" : "NtWait");
    Ret(ctx, tov::Wait(*o, ctx.r6.u32));
}

// KeWaitForSingleObject(object*, reason, mode, alertable, timeout*)
PPC_FUNC(__imp__KeWaitForSingleObject) {
    tov::Log("KeWait 0x%x timeout=0x%x lr 0x%llx\n", ctx.r3.u32, ctx.r7.u32, (unsigned long long)ctx.lr);
    tov::BlockedScope blocked(ctx.r3.u32, uint32_t(ctx.lr), ctx.r7.u32 ? "KeWait (timed)" : "KeWait");
    if (!tov::IsHandleObject(ctx.r3.u32)) return Ret(ctx, tov::WaitDispatcher(ctx.r3.u32, ctx.r7.u32));
    auto o = FromGuestObject(ctx.r3.u32);
    if (!o) return Ret(ctx, tov::kStatusInvalidHandle);
    Ret(ctx, tov::Wait(*o, ctx.r7.u32));
}

// ObReferenceObjectByHandle(handle, object type, void** object)
PPC_FUNC(__imp__ObReferenceObjectByHandle) {
    const uint32_t obj = tov::GuestObjectFor(ctx.r3.u32);
    if (!obj) return Ret(ctx, tov::kStatusInvalidHandle);
    if (ctx.r5.u32) Store32(ctx.r5.u32, obj);
    Ret(ctx, tov::kStatusSuccess);
}
PPC_FUNC(__imp__ObDereferenceObject) { Ret(ctx, 0); }
PPC_FUNC(__imp__ObReferenceObject) { Ret(ctx, 0); }

static thread_local KObject* t_self = nullptr;

static void FinishThread(KObject* o, uint32_t code) {
    { std::lock_guard<std::mutex> lock(o->m); o->exit_code = code; o->finished = true; }
    o->cv.notify_all();
}

// ExCreateThread(HANDLE*, stack size, thread id*, xapi startup, start routine, context, flags)
// The guest runs `xapi startup(start routine, context)` on the new thread (CREATE_SUSPENDED = flag 1).
PPC_FUNC(__imp__ExCreateThread) {
    auto o = std::make_shared<KObject>();
    o->kind = KObject::Thread;
    const uint32_t startup = ctx.r6.u32, routine = ctx.r7.u32, context = ctx.r8.u32, flags = ctx.r9.u32;
    o->suspended = flags & 1;
    if (flags >> 24) o->cpu = uint32_t(__builtin_ctz(flags >> 24));  // the top byte of the creation flags is a processor mask
    static uint32_t next_id = 2;
    if (ctx.r5.u32) Store32(ctx.r5.u32, next_id++);
    KObject* raw = o.get();
    o->host = std::thread([raw, startup, routine, context] {
        {
            std::unique_lock<std::mutex> lock(raw->m);
            raw->cv.wait(lock, [&] { return !raw->suspended; });
        }
        t_self = raw;
        *tov::ThreadCpuByte() = uint8_t(raw->cpu);
        raw->cpu_byte = tov::ThreadCpuByte();
        tov::Log("guest thread starts at 0x%08x routine 0x%08x\n", startup, routine);
        // Without an xapi startup the routine itself is the entry point and receives the context.
        const uint32_t entry = startup ? startup : routine;
        PPCFunc* fn = tov::FunctionAt(entry);
        if (!fn) {
            fprintf(stderr, "[tov] thread start 0x%08x has no recompiled function\n", entry);
            _exit(4);
        }
        const uint32_t r = startup ? tov::CallGuest(fn, routine, context, raw->cpu) : tov::CallGuest(fn, context, 0, raw->cpu);
        tov::Log("guest thread routine 0x%08x returned 0x%x\n", routine, r);
        FinishThread(raw, r);
    });
    const uint32_t h = NewHandle(o);
    tov::Log("ExCreateThread -> 0x%x start 0x%08x routine 0x%08x suspended=%d flags 0x%x lr 0x%llx\n", h, startup, routine, int(o->suspended), flags, (unsigned long long)ctx.lr);
    Store32(ctx.r3.u32, h);
    Ret(ctx, tov::kStatusSuccess);
}

static void Resume(uint32_t handle) {
    auto o = Find(handle);
    if (!o) return;
    { std::lock_guard<std::mutex> lock(o->m); o->suspended = false; }
    o->cv.notify_all();
}
PPC_FUNC(__imp__NtResumeThread) { Resume(ctx.r3.u32); Ret(ctx, tov::kStatusSuccess); }
PPC_FUNC(__imp__KeResumeThread) { Resume(Load32(ctx.r3.u32)); Ret(ctx, 1); }
PPC_FUNC(__imp__NtSuspendThread) { Ret(ctx, tov::kStatusSuccess); }
PPC_FUNC(__imp__KeSetBasePriorityThread) { Ret(ctx, 0); }
PPC_FUNC(__imp__KeQueryBasePriorityThread) { Ret(ctx, 0); }
// KeSetAffinityThread(KTHREAD*, mask): the lowest processor of the mask is the one the thread reports from then on.
PPC_FUNC(__imp__KeSetAffinityThread) {
    if (auto o = FromGuestObject(ctx.r3.u32); o && ctx.r4.u32) {
        o->cpu = uint32_t(__builtin_ctz(ctx.r4.u32));
        tov::Log("KeSetAffinityThread 0x%x mask 0x%x self %d lr 0x%llx\n", ctx.r3.u32, ctx.r4.u32, int(o.get() == t_self), (unsigned long long)ctx.lr);
        if (uint8_t* byte = o->cpu_byte.load()) *byte = uint8_t(o->cpu);
    }
    Ret(ctx, 0);
}
// A terminated thread is signalled like a returned one: the guest joins it with a wait on the thread handle.
PPC_FUNC(__imp__ExTerminateThread) {
    tov::Log("ExTerminateThread(0x%x)\n", ctx.r3.u32);
    if (t_self) FinishThread(t_self, ctx.r3.u32);
    pthread_exit(nullptr);
}

// KeDelayExecutionThread(mode, alertable, interval*)
PPC_FUNC(__imp__KeDelayExecutionThread) {
    const int64_t t = ctx.r5.u32 ? static_cast<int64_t>(tov::Load64(ctx.r5.u32)) : 0;
    std::this_thread::sleep_for(std::chrono::nanoseconds(t < 0 ? -t * 100 : 0));
    Ret(ctx, tov::kStatusSuccess);
}

// KeQueryPerformanceFrequency(LARGE_INTEGER*): the 360 time base runs at 50 MHz.
PPC_FUNC(__imp__KeQueryPerformanceFrequency) { tov::Store64(ctx.r3.u32, 50000000); Ret(ctx, 0); }

PPC_FUNC(__imp__KeQuerySystemTime) {
    using namespace std::chrono;
    // FILETIME: 100 ns units since 1601-01-01
    const int64_t unix_ns = duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
    tov::Store64(ctx.r3.u32, uint64_t(unix_ns / 100) + 116444736000000000ull);
    Ret(ctx, 0);
}

// KeInitializeSemaphore(sem, count, limit)
PPC_FUNC(__imp__KeInitializeSemaphore) {
    const uint32_t p = ctx.r3.u32;
    std::lock_guard<std::mutex> lock(tov::g_disp_mutex);
    Ptr<uint8_t>(p)[0] = 5;
    Store32(p + 4, ctx.r4.u32);
    Store32(p + 0x10, ctx.r5.u32);
}
// KeReleaseSemaphore(sem, increment, adjustment, wait): returns the previous count
PPC_FUNC(__imp__KeReleaseSemaphore) {
    std::lock_guard<std::mutex> lock(tov::g_disp_mutex);
    const int32_t previous = tov::Signal(ctx.r3.u32);
    Store32(ctx.r3.u32 + 4, uint32_t(previous + int32_t(ctx.r5.u32)));
    tov::g_disp_cv.notify_all();
    Ret(ctx, uint32_t(previous));
}
// KeWaitForMultipleObjects(count, objects**, wait type (0 all, 1 any), reason, mode, alertable, timeout*, wait block*)
PPC_FUNC(__imp__KeWaitForMultipleObjects) {
    const uint32_t count = ctx.r3.u32, list = ctx.r4.u32, any = ctx.r5.u32 == 1, timeout = ctx.r9.u32;
    tov::BlockedScope blocked(list, uint32_t(ctx.lr), "KeWaitForMultipleObjects");
    bool mixed = false;
    for (uint32_t i = 0; i < count; ++i) mixed |= tov::IsHandleObject(Load32(list + 4 * i));
    if (mixed) {
        // Handle-backed objects keep their own mutex and condition variable, dispatcher objects live in guest memory: poll all of them.
        // g_disp_mutex is taken before an object's mutex, and nothing else nests the two.
        const bool timed = timeout != 0;
        const int64_t t = timed ? static_cast<int64_t>(tov::Load64(timeout)) : 0;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(t < 0 ? -t * 100 : 0);
        for (;;) {
            {
                std::lock_guard<std::mutex> disp(tov::g_disp_mutex);
                std::vector<std::shared_ptr<KObject>> objects(count);
                std::vector<bool> ready(count);
                uint32_t ready_count = 0;
                for (uint32_t i = 0; i < count; ++i) {
                    const uint32_t obj = Load32(list + 4 * i);
                    if (tov::IsHandleObject(obj)) {
                        objects[i] = FromGuestObject(obj);
                        if (!objects[i]) { ready[i] = true; ++ready_count; continue; }
                        std::lock_guard<std::mutex> lock(objects[i]->m);
                        ready[i] = objects[i]->kind == KObject::Event ? objects[i]->signaled : objects[i]->kind == KObject::Semaphore ? objects[i]->count > 0 : objects[i]->finished;
                    } else {
                        ready[i] = tov::Signal(obj) > 0;
                    }
                    ready_count += ready[i];
                }
                if (any ? ready_count > 0 : ready_count == count) {
                    for (uint32_t i = 0; i < count; ++i) {
                        if (!ready[i]) continue;
                        if (objects[i]) {
                            std::lock_guard<std::mutex> lock(objects[i]->m);
                            if (objects[i]->kind == KObject::Event && !objects[i]->manual_reset) objects[i]->signaled = false;
                            if (objects[i]->kind == KObject::Semaphore) --objects[i]->count;
                        } else {
                            tov::TryAcquire(Load32(list + 4 * i));
                        }
                        if (any) return Ret(ctx, i);
                    }
                    return Ret(ctx, 0);
                }
            }
            if (timed && std::chrono::steady_clock::now() >= deadline) return Ret(ctx, tov::kStatusTimeout);
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    }
    for (;;) {
        std::unique_lock<std::mutex> lock(tov::g_disp_mutex);
        auto ready = [&]() -> int {
            for (uint32_t i = 0; i < count; ++i) {
                const uint32_t obj = Load32(list + 4 * i);
                if (tov::Signal(obj) > 0) { if (any) { tov::TryAcquire(obj); return int(i); } }
                else if (!any) return -1;
            }
            if (!any) { for (uint32_t i = 0; i < count; ++i) tov::TryAcquire(Load32(list + 4 * i)); return 0; }
            return -1;
        };
        int hit = -1;
        if (timeout == 0) { tov::g_disp_cv.wait(lock, [&] { return (hit = ready()) >= 0; }); }
        else {
            const int64_t t = static_cast<int64_t>(tov::Load64(timeout));
            const auto dur = std::chrono::nanoseconds(t < 0 ? -t * 100 : 0);
            if (!tov::g_disp_cv.wait_for(lock, dur, [&] { return (hit = ready()) >= 0; })) return Ret(ctx, tov::kStatusTimeout);
        }
        return Ret(ctx, uint32_t(hit));
    }
}

namespace tov {
// Prints the waits that have been blocking for at least `min_seconds`, one line each.
void PrintBlockedWaits(double min_seconds) {
    std::lock_guard<std::mutex> lock(g_blocked_mutex);
    const auto now = std::chrono::steady_clock::now();
    for (const auto& [tid, w] : g_blocked) {
        const double s = std::chrono::duration<double>(now - w.since).count();
        if (s >= min_seconds) fprintf(stderr, "[tov]   blocked %.0f s: %s on 0x%08x from guest 0x%08x\n", s, w.api, w.what, w.lr);
    }
}
}  // namespace tov
