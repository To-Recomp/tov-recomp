// The few things the runtime needs from the operating system that differ between Linux and Windows. GPL v3, see ../../LICENSE.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <sys/types.h>

namespace tov::host {

// Process-wide settings, once at start. On Windows: 1 ms sleeps and timeouts (the default step is 15.6 ms, which
// slows the guest's polling loops and the vertical blank).
void Init();

// The guest address space: 4 GiB, zero filled and lazily backed, with the 512 MiB of physical memory visible at
// 0xA0000000, 0xC0000000 and 0xE0000000 (three views of the same pages). Null (with a message) on failure.
uint8_t* MapGuestSpace();
// Gives pages of the guest space (outside the physical views) back; they read as zero afterwards.
void DiscardPages(void* p, size_t size);

uint32_t ThreadId();
// Thrown to end the calling guest thread from inside guest code (ExTerminateThread); caught where the thread was entered.
// An exception, not pthread_exit: glibc's forced unwinding crashes in a binary that carries its own unwinder (Zig builds).
struct ThreadExit {};

// Binary file descriptors. `directory` opens a handle that only stands for the directory.
int OpenFile(const std::string& path, bool writable, bool directory);
void CreateEmptyFile(const std::string& path);
ssize_t ReadAt(int fd, void* buffer, size_t size, uint64_t offset);
ssize_t WriteAt(int fd, const void* buffer, size_t size, uint64_t offset);

// Prints the faulting guest (or host) address and exits with status 139.
void InstallFaultHandler(const uint8_t* guest_base);

// Where saves and the guest's cache drive go without TOV_CACHE, and compiled shaders without XDG_CACHE_HOME.
std::string DefaultCacheRoot();
std::string UserCacheDir();

}  // namespace tov::host
