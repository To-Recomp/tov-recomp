// Guest address space and helpers shared by the runtime. GPL v3, see ../../LICENSE.
#pragma once

#include <cstdint>
#include <cstdio>
#include "ppc_config.h"
#include "ppc_context.h"

namespace tov {

// Host pointer to guest address 0. The guest space is 4 GiB; recompiled code adds a 32-bit guest address to it.
extern uint8_t* g_base;

template <class T>
inline T* Ptr(uint32_t guest) { return reinterpret_cast<T*>(g_base + guest); }

inline uint32_t Be32(uint32_t v) { return __builtin_bswap32(v); }
inline uint16_t Be16(uint16_t v) { return __builtin_bswap16(v); }
inline uint32_t Load32(uint32_t guest) { return Be32(*Ptr<uint32_t>(guest)); }
inline void Store32(uint32_t guest, uint32_t v) { *Ptr<uint32_t>(guest) = Be32(v); }
inline uint64_t Be64(uint64_t v) { return __builtin_bswap64(v); }
inline uint64_t Load64(uint32_t guest) { return Be64(*Ptr<uint64_t>(guest)); }
inline void Store64(uint32_t guest, uint64_t v) { *Ptr<uint64_t>(guest) = Be64(v); }
inline uint16_t Load16(uint32_t guest) { return Be16(*Ptr<uint16_t>(guest)); }
inline void Store16(uint32_t guest, uint16_t v) { *Ptr<uint16_t>(guest) = Be16(v); }

// Reserves the 4 GiB space (lazily backed, zero filled). Returns false on failure.
bool MapGuestMemory();

// Guest heap regions. All sizes round up to the page size (4 KiB); results are zero filled.
uint32_t AllocVirtual(uint32_t size, uint32_t align = 0x10000);
uint32_t AllocPhysical(uint32_t size, uint32_t align = 0x1000);
// Releases a block returned by AllocVirtual (the whole block, whatever `size` says). False when `addr` is not a block start.
bool FreeVirtual(uint32_t addr, uint32_t size);

// Copies the plain PE image to its load address and fills the indirect-call table from PPCFuncMappings.
bool LoadImage(const uint8_t* pe, size_t size);

// Debug log to stderr, enabled with TOV_LOG=1 (always on for fatal messages).
void Log(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
extern bool g_log;

// Runs a guest function on a fresh thread context with its own stack and TLS block; returns r3.
void SignalEventHandle(uint32_t handle);
// Runs a guest function on the calling host thread. `cpu` is the processor number the thread reports (PCR+0x10C); the default
// keeps the thread's current one (0 for a thread that never had one).
constexpr uint32_t kKeepCpu = ~0u;
uint32_t CallGuest(PPCFunc* fn, uint32_t r3 = 0, uint32_t r4 = 0, uint32_t cpu = kKeepCpu);
// Delivers an interrupt: runs the guest handler on the calling host thread as processor `cpu`, one handler at a time per processor
// (the console serialises the interrupts of a processor; the title's handlers rely on it).
uint32_t RunInterrupt(PPCFunc* fn, uint32_t source, uint32_t user_data, uint32_t cpu);
// What the game's busy loops wait for is produced by the vertical blank and the command processor, which announce it
// with NotifyProgress. On Linux WaitProgress returns at once if anything was announced since the calling thread's last
// call, else at the next announcement, or after 1 ms. On Windows it only yields.
void NotifyProgress();
void WaitProgress();
// Moves the calling host thread to a processor number (KeSetAffinityThread on itself).
void SetCurrentCpu(uint32_t cpu);
// The byte holding the calling thread's processor number; another thread may write it to move this one (KeSetAffinityThread).
uint8_t* ThreadCpuByte();
void PrintBlockedWaits(double min_seconds);  // guest threads blocked in a kernel wait, with the state of what they wait on, for the GPU stall report
void PrintJournal(uint32_t count);           // the last signal and wait operations, oldest first
// Recompiled function at a guest address, or nullptr.
PPCFunc* FunctionAt(uint32_t guest);

}  // namespace tov
