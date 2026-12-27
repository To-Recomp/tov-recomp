// GPL v3, see ../../LICENSE.
#include "host.h"

#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmsystem.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <csignal>
#include <pthread.h>
#include <sys/mman.h>
#endif

namespace tov::host {

namespace {
constexpr uint64_t kSpace = 0x100000000ull;
constexpr uint64_t kPhysical = 0x20000000ull;
constexpr uint64_t kViews[] = {0xA0000000ull, 0xC0000000ull, 0xE0000000ull};
const uint8_t* g_guest_base = nullptr;

// Formats into a fixed buffer and writes it in one call: usable from a fault handler.
void ReportFault(unsigned code, const uint8_t* addr) {
    char buf[160];
    int n;
    if (addr >= g_guest_base && addr < g_guest_base + kSpace)
        n = snprintf(buf, sizeof buf, "[tov] fatal signal %u: guest address 0x%08llx\n", code, (unsigned long long)(addr - g_guest_base));
    else
        n = snprintf(buf, sizeof buf, "[tov] fatal signal %u: host address %p\n", code, (const void*)addr);
    (void)!write(2, buf, n);
}
}  // namespace

#ifdef _WIN32

void Init() {
    timeBeginPeriod(1);
    // Windows 11 drops the request for processes whose window is hidden or covered unless told not to.
    PROCESS_POWER_THROTTLING_STATE state{PROCESS_POWER_THROTTLING_CURRENT_VERSION, PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION, 0};
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof state);
}

uint8_t* MapGuestSpace() {
    // VirtualAlloc2 and MapViewOfFile3 (Windows 10 1803) place views inside a reservation without a window in which
    // another allocation could take the addresses; they are only exported by kernelbase.
    const HMODULE kernelbase = GetModuleHandleA("kernelbase.dll");
    const auto alloc = reinterpret_cast<decltype(&::VirtualAlloc2)>(GetProcAddress(kernelbase, "VirtualAlloc2"));
    const auto map = reinterpret_cast<decltype(&::MapViewOfFile3)>(GetProcAddress(kernelbase, "MapViewOfFile3"));
    if (!alloc || !map) {
        fprintf(stderr, "[tov] Windows 10 1803 or newer is needed\n");
        return nullptr;
    }
    auto* base = static_cast<uint8_t*>(alloc(nullptr, nullptr, kSpace, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
    const HANDLE section = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, DWORD(kPhysical), nullptr);
    if (!base || !section) {
        fprintf(stderr, "[tov] cannot reserve the 4 GiB guest space (error %lu)\n", GetLastError());
        return nullptr;
    }
    // Split the placeholder at each view. Everything below the first one is committed at once: commit charge only, pages
    // are backed when first touched (and system calls can write into them, unlike with commit on fault).
    for (uint64_t view : kViews) VirtualFree(base + view, kPhysical, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
    if (!alloc(nullptr, base, kViews[0], MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0)) {
        fprintf(stderr, "[tov] cannot commit guest memory (error %lu); is the page file disabled?\n", GetLastError());
        return nullptr;
    }
    for (uint64_t view : kViews)
        if (!map(section, nullptr, base + view, 0, kPhysical, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0)) {
            fprintf(stderr, "[tov] cannot map a physical memory view (error %lu)\n", GetLastError());
            return nullptr;
        }
    CloseHandle(section);
    return base;
}

void DiscardPages(void* p, size_t size) {
    VirtualFree(p, size, MEM_DECOMMIT);
    VirtualAlloc(p, size, MEM_COMMIT, PAGE_READWRITE);
}

uint32_t ThreadId() { return GetCurrentThreadId(); }
void ExitThread() { ::ExitThread(0); }

int OpenFile(const std::string& path, bool writable, bool directory) {
    // The C runtime cannot open a directory; the descriptor only has to be valid and closable.
    if (directory) return _open("NUL", _O_RDONLY);
    return _open(path.c_str(), (writable ? _O_RDWR : _O_RDONLY) | _O_BINARY);
}
void CreateEmptyFile(const std::string& path) {
    const int fd = _open(path.c_str(), _O_CREAT | _O_WRONLY | _O_BINARY, _S_IREAD | _S_IWRITE);
    if (fd >= 0) _close(fd);
}

ssize_t ReadAt(int fd, void* buffer, size_t size, uint64_t offset) {
    OVERLAPPED at{};
    at.Offset = DWORD(offset);
    at.OffsetHigh = DWORD(offset >> 32);
    DWORD n = 0;
    if (ReadFile(reinterpret_cast<HANDLE>(_get_osfhandle(fd)), buffer, DWORD(size), &n, &at)) return n;
    return GetLastError() == ERROR_HANDLE_EOF ? 0 : -1;
}
ssize_t WriteAt(int fd, const void* buffer, size_t size, uint64_t offset) {
    OVERLAPPED at{};
    at.Offset = DWORD(offset);
    at.OffsetHigh = DWORD(offset >> 32);
    DWORD n = 0;
    return WriteFile(reinterpret_cast<HANDLE>(_get_osfhandle(fd)), buffer, DWORD(size), &n, &at) ? ssize_t(n) : -1;
}

static LONG WINAPI OnFault(EXCEPTION_POINTERS* info) {
    const EXCEPTION_RECORD& r = *info->ExceptionRecord;
    const bool access = r.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r.NumberParameters >= 2;
    ReportFault(unsigned(r.ExceptionCode), access ? reinterpret_cast<const uint8_t*>(r.ExceptionInformation[1])
                                                  : static_cast<const uint8_t*>(r.ExceptionAddress));
    _exit(139);
}
void InstallFaultHandler(const uint8_t* guest_base) {
    g_guest_base = guest_base;
    SetUnhandledExceptionFilter(OnFault);
}

std::string UserCacheDir() {
    const char* local = getenv("LOCALAPPDATA");
    return local ? local : ".";
}
std::string DefaultCacheRoot() { return UserCacheDir() + "/tov-recomp/save/cache"; }

#else

void Init() {}

uint8_t* MapGuestSpace() {
    void* p = mmap(nullptr, kSpace, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
        perror("mmap of the 4 GiB guest space");
        return nullptr;
    }
    auto* base = static_cast<uint8_t*>(p);
    const int fd = memfd_create("tov-physical", 0);
    if (fd < 0 || ftruncate(fd, kPhysical) != 0) {
        perror("physical memory backing");
        return nullptr;
    }
    for (uint64_t view : kViews) {
        if (mmap(base + view, kPhysical, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED) {
            perror("physical memory view");
            return nullptr;
        }
    }
    close(fd);
    return base;
}

void DiscardPages(void* p, size_t size) { madvise(p, size, MADV_DONTNEED); }  // anonymous private pages read as zero afterwards

uint32_t ThreadId() { return uint32_t(gettid()); }
void ExitThread() { pthread_exit(nullptr); }

int OpenFile(const std::string& path, bool writable, bool directory) {
    return open(path.c_str(), directory ? O_RDONLY | O_DIRECTORY : (writable ? O_RDWR : O_RDONLY));
}
void CreateEmptyFile(const std::string& path) {
    const int fd = open(path.c_str(), O_CREAT | O_WRONLY, 0644);
    if (fd >= 0) close(fd);
}
ssize_t ReadAt(int fd, void* buffer, size_t size, uint64_t offset) { return pread(fd, buffer, size, offset); }
ssize_t WriteAt(int fd, const void* buffer, size_t size, uint64_t offset) { return pwrite(fd, buffer, size, offset); }

static void OnFault(int sig, siginfo_t* info, void*) {
    ReportFault(unsigned(sig), static_cast<const uint8_t*>(info->si_addr));
    _exit(139);
}
void InstallFaultHandler(const uint8_t* guest_base) {
    g_guest_base = guest_base;
    struct sigaction sa{};
    sa.sa_sigaction = OnFault;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);
}

std::string UserCacheDir() {
    const char* home = getenv("HOME");
    return home ? std::string(home) + "/.cache" : "/var/tmp";
}
std::string DefaultCacheRoot() { return "/var/tmp/tov-save/cache"; }

#endif

}  // namespace tov::host
