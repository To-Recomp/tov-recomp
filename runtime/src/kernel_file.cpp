// File imports: guest paths on the disc or the "game:" drive resolve into a host directory holding the extracted data.
// Read only. GPL v3, see ../../LICENSE.
#include <algorithm>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

#include "format.h"
#include "guest.h"

namespace tov {
std::string g_data_root;   // host directory with the extracted disc data; set by main from --data (read only)
std::string g_cache_root;  // writable host directory standing in for the cache partition and cache: drive

// Content packages (saves) mounted by XamContentCreateEx under a root name such as "save": guest "save:\\file" is <host>/file.
static std::mutex g_mount_mutex;
static std::map<std::string, std::string> g_mounts;
void MountContent(const std::string& name, const std::string& host) {
    std::lock_guard<std::mutex> lock(g_mount_mutex);
    std::string n = name;
    for (auto& c : n) c = tolower((unsigned char)c);
    g_mounts[n] = host;
}
bool UnmountContent(const std::string& name) {
    std::lock_guard<std::mutex> lock(g_mount_mutex);
    std::string n = name;
    for (auto& c : n) c = tolower((unsigned char)c);
    return g_mounts.erase(n) != 0;
}
}

using namespace tov;

namespace {
constexpr uint32_t kStatusSuccess = 0, kStatusNoSuchFile = 0xC000000F, kStatusObjectNameNotFound = 0xC0000034,
                   kStatusInvalidHandle = 0xC0000008, kStatusEndOfFile = 0xC0000011, kStatusNotImplemented = 0xC0000002;

struct OpenFile { int fd; std::string path; uint64_t position = 0; bool dir = false; std::vector<std::string> entries; size_t next_entry = 0; bool listed = false; bool delete_on_close = false; };
std::mutex g_files_mutex;
std::map<uint32_t, OpenFile> g_files;
uint32_t g_next_file = 0x8000;

std::string Lower(std::string s) { for (auto& c : s) c = tolower((unsigned char)c); return s; }

struct Resolved { std::string host; bool writable = false; bool exists = false; };

// Resolve a guest path to a host path, matching each existing component case-insensitively. Disc paths ("game:", "d:",
// the CD-ROM device) go to the read-only data root, "cache:" and the hard-disk partitions to the writable cache root.
// When the final component is missing, `host` is still filled (parent existing) and `exists` is false.
Resolved Resolve(std::string guest) {
    for (auto& c : guest) if (c == '\\') c = '/';
    static const char* disc[] = {"/device/cdrom0/", "game:/", "d:/", "/??/d:/", "/device/image/"};
    static const char* disk[] = {"cache:/", "/device/harddisk0/partition0/", "/device/harddisk0/partition1/", "/device/harddisk0/cache0/", "/device/harddisk0/cache1/"};
    std::string low = Lower(guest);
    Resolved r;
    std::string root;
    auto strip = [&](const char* p) { guest = guest.substr(strlen(p)); root = ""; };
    {
        std::lock_guard<std::mutex> lock(g_mount_mutex);
        const size_t colon = low.find(":/");
        const std::string name = colon == std::string::npos ? (!low.empty() && low.back() == ':' ? low.substr(0, low.size() - 1) : "") : low.substr(0, colon);
        auto m = name.empty() ? g_mounts.end() : g_mounts.find(name);
        if (m != g_mounts.end()) {
            root = m->second;
            r.writable = true;
            guest = colon == std::string::npos ? std::string() : guest.substr(colon + 2);
        }
    }
    if (root.empty())
        for (const char* p : disc) if (low.rfind(p, 0) == 0) { strip(p); root = g_data_root; break; }
    if (root.empty())
        for (const char* p : disk) if (low.rfind(p, 0) == 0) { strip(p); root = g_cache_root; r.writable = true; break; }
    if (root.empty()) {  // exact device names without a trailing separator
        for (const char* p : {"cache:", "/device/harddisk0/partition0", "/device/harddisk0/partition1"})
            if (low == p) { guest.clear(); root = g_cache_root; r.writable = true; break; }
        if (low == "game:" || low == "d:") { guest.clear(); root = g_data_root; }
    }
    if (root.empty()) return r;
    while (!guest.empty() && guest[0] == '/') guest.erase(0, 1);
    std::string host = root;
    size_t pos = 0;
    r.exists = true;
    while (pos < guest.size()) {
        size_t end = guest.find('/', pos);
        if (end == std::string::npos) end = guest.size();
        const std::string part = guest.substr(pos, end - pos);
        const bool last = end >= guest.size();
        pos = end + 1;
        if (part.empty() || part == ".") continue;
        std::string match;
        if (DIR* d = opendir(host.c_str())) {
            while (dirent* e = readdir(d))
                if (Lower(e->d_name) == Lower(part)) { match = e->d_name; break; }
            closedir(d);
        }
        if (match.empty()) {
            r.exists = false;
            if (!last) { r.host.clear(); return r; }
            r.host = host + "/" + part;
            return r;
        }
        host += "/" + match;
    }
    r.host = host;
    return r;
}

std::string ObjectName(uint32_t attr) {  // OBJECT_ATTRIBUTES: root dir, ANSI_STRING*, attributes
    const uint32_t name = Load32(attr + 4);
    return GuestString(Load32(name + 4), Load16(name));
}

void IoStatus(uint32_t iosb, uint32_t status, uint32_t info) {
    if (!iosb) return;
    Store32(iosb, status);
    Store32(iosb + 4, info);
}
}  // namespace

static inline void Ret(PPCContext& ctx, uint32_t v) { ctx.r3.u64 = v; }

// NtCreateFile(HANDLE*, access, OBJECT_ATTRIBUTES*, IO_STATUS_BLOCK*, alloc size*, attributes, share, disposition, options)
// NtOpenFile(HANDLE*, access, OBJECT_ATTRIBUTES*, IO_STATUS_BLOCK*, share, options)
// Dispositions: 0 supersede, 1 open, 2 create, 3 open-if, 4 overwrite, 5 overwrite-if. Option bit 0: directory file.
static void OpenCommon(PPCContext& ctx, uint32_t disposition, uint32_t options) {
    const std::string guest = ObjectName(ctx.r5.u32);
    Resolved r = Resolve(guest);
    // The game asks for the US voice and sound-bank names (snd\US_*.se3, US_StrConfig.stp) while its language setting is
    // unresolved; a disc that only has the plain names (the Japan one) serves them instead.
    if (!r.exists) {
        const std::string low = Lower(guest);
        const size_t at = low.find("\\snd\\us_");
        if (at != std::string::npos) {
            std::string plain = guest;
            plain.erase(at + 5, 3);
            const Resolved alt = Resolve(plain);
            if (alt.exists) r = alt;
        }
    }
    // Movies need the XMV player and XMA decoder (not implemented): report them missing so the game skips them.
    // TOV_PLAY_MOVIES=1 opens them anyway.
    static const bool play_movies = getenv("TOV_PLAY_MOVIES") != nullptr;
    if (!play_movies && Lower(guest).find("\\movie\\") != std::string::npos && Lower(guest).rfind(".dat") != std::string::npos) {
        r.exists = false;
        r.writable = false;
    }
    Log("open '%s' -> '%s' %s disp=%u\n", guest.c_str(), r.host.c_str(), r.exists ? "exists" : "missing", disposition);
    const bool want_create = disposition == 0 || disposition == 2 || disposition == 3 || disposition == 5;
    if (r.host.empty() || (!r.exists && !(want_create && r.writable))) {
        IoStatus(ctx.r6.u32, kStatusObjectNameNotFound, 0);
        return Ret(ctx, kStatusObjectNameNotFound);
    }
    if (!r.exists) {
        if (options & 1) mkdir(r.host.c_str(), 0755);
        else close(open(r.host.c_str(), O_CREAT | O_WRONLY, 0644));
    } else if (r.writable && (disposition == 0 || disposition == 4 || disposition == 5)) {
        truncate(r.host.c_str(), 0);
    }
    struct stat st;
    if (stat(r.host.c_str(), &st) != 0) {
        IoStatus(ctx.r6.u32, kStatusNoSuchFile, 0);
        return Ret(ctx, kStatusNoSuchFile);
    }
    const bool dir = S_ISDIR(st.st_mode);
    const int fd = open(r.host.c_str(), dir ? O_RDONLY | O_DIRECTORY : (r.writable ? O_RDWR : O_RDONLY));
    if (fd < 0) {
        IoStatus(ctx.r6.u32, kStatusNoSuchFile, 0);
        return Ret(ctx, kStatusNoSuchFile);
    }
    std::lock_guard<std::mutex> lock(g_files_mutex);
    const uint32_t h = g_next_file;
    g_next_file += 4;
    g_files[h] = {fd, r.host, 0, dir};
    Store32(ctx.r3.u32, h);
    IoStatus(ctx.r6.u32, kStatusSuccess, r.exists ? 1 : 2);  // FILE_OPENED / FILE_CREATED
    Ret(ctx, kStatusSuccess);
}
PPC_FUNC(__imp__NtCreateFile) { OpenCommon(ctx, ctx.r10.u32, Load32(ctx.r1.u32 + 0x54)); }
PPC_FUNC(__imp__NtOpenFile) { OpenCommon(ctx, 1, ctx.r8.u32); }

// NtWriteFile(handle, event, apc routine, apc context, IO_STATUS_BLOCK*, buffer, length, LARGE_INTEGER* offset)
PPC_FUNC(__imp__NtWriteFile) {
    OpenFile f;
    {
        std::lock_guard<std::mutex> lock(g_files_mutex);
        auto it = g_files.find(ctx.r3.u32);
        if (it == g_files.end()) return Ret(ctx, kStatusInvalidHandle);
        if (ctx.r10.u32) it->second.position = Load64(ctx.r10.u32);
        f = it->second;
    }
    const ssize_t n = pwrite(f.fd, Ptr<void>(ctx.r8.u32), ctx.r9.u32, f.position);
    const uint32_t status = n < 0 ? kStatusNotImplemented : kStatusSuccess;
    if (n > 0) { std::lock_guard<std::mutex> lock(g_files_mutex); g_files[ctx.r3.u32].position = f.position + n; }
    IoStatus(ctx.r7.u32, status, n < 0 ? 0 : uint32_t(n));
    Ret(ctx, status);
}
PPC_FUNC(__imp__NtFlushBuffersFile) { IoStatus(ctx.r4.u32, kStatusSuccess, 0); Ret(ctx, kStatusSuccess); }

// Closing is handled by the generic NtClose in kernel_objects.cpp for object handles; file handles live above 0x8000.
bool CloseFileHandle(uint32_t h) {
    std::lock_guard<std::mutex> lock(g_files_mutex);
    auto it = g_files.find(h);
    if (it == g_files.end()) return false;
    close(it->second.fd);
    if (it->second.delete_on_close) {
        if (it->second.dir) rmdir(it->second.path.c_str());
        else unlink(it->second.path.c_str());
    }
    g_files.erase(it);
    return true;
}

// NtReadFile(handle, event, apc routine, apc context, IO_STATUS_BLOCK*, buffer, length, LARGE_INTEGER* offset)
PPC_FUNC(__imp__NtReadFile) {
    OpenFile f;
    {
        std::lock_guard<std::mutex> lock(g_files_mutex);
        auto it = g_files.find(ctx.r3.u32);
        if (it == g_files.end()) return Ret(ctx, kStatusInvalidHandle);
        f = it->second;
        if (ctx.r10.u32) it->second.position = Load64(ctx.r10.u32);
        f.position = it->second.position;
    }
    const uint32_t len = ctx.r9.u32;
    const ssize_t n = pread(f.fd, Ptr<void>(ctx.r8.u32), len, f.position);
    if (n < 0) { IoStatus(ctx.r7.u32, kStatusNoSuchFile, 0); return Ret(ctx, kStatusNoSuchFile); }
    {
        std::lock_guard<std::mutex> lock(g_files_mutex);
        g_files[ctx.r3.u32].position = f.position + n;
    }
    const uint32_t status = (n == 0 && len) ? kStatusEndOfFile : kStatusSuccess;
    IoStatus(ctx.r7.u32, status, uint32_t(n));
    Log("NtReadFile 0x%x len %u -> %lld event 0x%x apc 0x%x\n", ctx.r3.u32, len, (long long)n, ctx.r4.u32, ctx.r5.u32);
    // Reads complete synchronously; async callers are notified through the event and the APC routine.
    if (ctx.r4.u32) SignalEventHandle(ctx.r4.u32);
    if (ctx.r5.u32) {
        if (PPCFunc* apc = FunctionAt(ctx.r5.u32)) CallGuest(apc, ctx.r6.u32, ctx.r7.u32);
    }
    Ret(ctx, status);
}

// NtQueryInformationFile(handle, IO_STATUS_BLOCK*, info*, length, class)
PPC_FUNC(__imp__NtQueryInformationFile) {
    Log("NtQueryInformationFile 0x%x class %u\n", ctx.r3.u32, ctx.r7.u32);
    OpenFile f;
    {
        std::lock_guard<std::mutex> lock(g_files_mutex);
        auto it = g_files.find(ctx.r3.u32);
        if (it == g_files.end()) return Ret(ctx, kStatusInvalidHandle);
        f = it->second;
    }
    struct stat st;
    fstat(f.fd, &st);
    const uint32_t info = ctx.r5.u32;
    switch (ctx.r7.u32) {
        case 5:  // FileStandardInformation: allocation, end of file, links, delete pending, directory
            Store64(info, uint64_t(st.st_size));
            Store64(info + 8, uint64_t(st.st_size));
            Store32(info + 16, 1);
            Ptr<uint8_t>(info)[20] = 0;
            Ptr<uint8_t>(info)[21] = f.dir;
            IoStatus(ctx.r4.u32, kStatusSuccess, 24);
            return Ret(ctx, kStatusSuccess);
        case 34:  // FileNetworkOpenInformation: times, allocation, end of file, attributes
            for (uint32_t o = 0; o < 32; o += 8) Store64(info + o, 0);
            Store64(info + 32, uint64_t(st.st_size));
            Store64(info + 40, uint64_t(st.st_size));
            Store32(info + 48, f.dir ? 0x10 : 0x80);
            IoStatus(ctx.r4.u32, kStatusSuccess, 56);
            return Ret(ctx, kStatusSuccess);
        case 14:  // FilePositionInformation
            Store64(info, f.position);
            IoStatus(ctx.r4.u32, kStatusSuccess, 8);
            return Ret(ctx, kStatusSuccess);
        default:
            Log("NtQueryInformationFile class %u not implemented\n", ctx.r7.u32);
            IoStatus(ctx.r4.u32, kStatusNotImplemented, 0);
            return Ret(ctx, kStatusNotImplemented);
    }
}

// NtSetInformationFile(handle, IO_STATUS_BLOCK*, info*, length, class): position (14), delete on close (13), rename (10),
// end of file (20); allocation size (19) and the rest are accepted and ignored.
PPC_FUNC(__imp__NtSetInformationFile) {
    Log("NtSetInformationFile 0x%x class %u\n", ctx.r3.u32, ctx.r7.u32);
    std::lock_guard<std::mutex> lock(g_files_mutex);
    auto it = g_files.find(ctx.r3.u32);
    if (it == g_files.end()) return Ret(ctx, kStatusInvalidHandle);
    OpenFile& f = it->second;
    switch (ctx.r7.u32) {
        case 14: f.position = Load64(ctx.r5.u32); break;
        case 13: f.delete_on_close = Ptr<uint8_t>(ctx.r5.u32)[0] != 0; break;
        case 20: if (ftruncate(f.fd, off_t(Load64(ctx.r5.u32))) != 0) Log("ftruncate failed\n"); break;
        case 10: {  // FILE_RENAME_INFORMATION: replace flag (1, padded to 4), root directory handle (4), ANSI_STRING name
            const uint32_t name = ctx.r5.u32 + 8;
            const Resolved to = Resolve(GuestString(Load32(name + 4), Load16(name)));
            if (to.host.empty() || !to.writable || rename(f.path.c_str(), to.host.c_str()) != 0) {
                IoStatus(ctx.r4.u32, kStatusNotImplemented, 0);
                return Ret(ctx, kStatusNotImplemented);
            }
            f.path = to.host;
            break;
        }
        default: Log("NtSetInformationFile class %u ignored\n", ctx.r7.u32); break;
    }
    IoStatus(ctx.r4.u32, kStatusSuccess, 0);
    Ret(ctx, kStatusSuccess);
}

// NtQueryVolumeInformationFile(handle, IO_STATUS_BLOCK*, info*, length, class): size (3), device (4), attributes (5).
PPC_FUNC(__imp__NtQueryVolumeInformationFile) {
    const uint32_t info = ctx.r5.u32;
    switch (ctx.r7.u32) {
        case 3:  // FileFsSizeInformation: total and free allocation units, sectors per unit, bytes per sector
            Store64(info, 0x100000);
            Store64(info + 8, 0x80000);
            Store32(info + 16, 8);
            Store32(info + 20, 512);
            IoStatus(ctx.r4.u32, kStatusSuccess, 24);
            return Ret(ctx, kStatusSuccess);
        case 4:  // FileFsDeviceInformation: device type (FILE_DEVICE_DISK = 7), characteristics
            Store32(info, 7);
            Store32(info + 4, 0);
            IoStatus(ctx.r4.u32, kStatusSuccess, 8);
            return Ret(ctx, kStatusSuccess);
        case 5:  // FileFsAttributeInformation: attributes, maximum name length, name length, name
            Store32(info, 0x1);
            Store32(info + 4, 255);
            Store32(info + 8, 4);
            memcpy(Ptr<char>(info + 12), "STFS", 4);
            IoStatus(ctx.r4.u32, kStatusSuccess, 16);
            return Ret(ctx, kStatusSuccess);
        default:
            Log("NtQueryVolumeInformationFile class %u not implemented\n", ctx.r7.u32);
            IoStatus(ctx.r4.u32, kStatusNotImplemented, 0);
            return Ret(ctx, kStatusNotImplemented);
    }
}

// NtQueryFullAttributesFile(OBJECT_ATTRIBUTES*, FILE_NETWORK_OPEN_INFORMATION*)
PPC_FUNC(__imp__NtQueryFullAttributesFile) {
    Log("NtQueryFullAttributesFile\n");
    const Resolved r = Resolve(ObjectName(ctx.r3.u32));
    struct stat st;
    if (!r.exists || stat(r.host.c_str(), &st) != 0) return Ret(ctx, kStatusObjectNameNotFound);
    const uint32_t p = ctx.r4.u32;
    for (uint32_t o = 0; o < 32; o += 8) Store64(p + o, 0);  // creation, access, write, change times
    Store64(p + 32, uint64_t(st.st_size));
    Store64(p + 40, uint64_t(st.st_size));
    Store32(p + 48, S_ISDIR(st.st_mode) ? 0x10 : 0x80);  // directory / normal
    Ret(ctx, kStatusSuccess);
}

// NtQueryDirectoryFile(handle, event, apc routine, apc context, IO_STATUS_BLOCK*, info*, length, class,
//                      return single entry, file name*, restart scan): class 1 = FileDirectoryInformation (ANSI names).
PPC_FUNC(__imp__NtQueryDirectoryFile) {
    constexpr uint32_t kNoMoreFiles = 0x80000006;
    const uint32_t out = ctx.r8.u32, length = ctx.r9.u32, cls = ctx.r10.u32;
    const uint32_t name_arg = Load32(ctx.r1.u32 + 0x5C), restart = Load32(ctx.r1.u32 + 0x64);
    std::lock_guard<std::mutex> lock(g_files_mutex);
    auto it = g_files.find(ctx.r3.u32);
    if (it == g_files.end()) return Ret(ctx, kStatusInvalidHandle);
    OpenFile& f = it->second;
    if (cls != 1 && cls != 2 && cls != 3) return Ret(ctx, kStatusNotImplemented);
    if (!f.listed || (restart & 0xFF)) {
        f.entries.clear();
        std::string mask = name_arg ? Lower(GuestString(Load32(name_arg + 4), Load16(name_arg))) : "*";
        if (DIR* d = opendir(f.path.c_str())) {
            while (dirent* e = readdir(d)) {
                const std::string n = e->d_name;
                if (n == "." || n == "..") continue;
                if (mask == "*" || mask == "*.*" || Lower(n) == mask) f.entries.push_back(n);
            }
            closedir(d);
        }
        std::sort(f.entries.begin(), f.entries.end(), [](const std::string& a, const std::string& b) { return Lower(a) < Lower(b); });
        f.next_entry = 0;
        f.listed = true;
    }
    if (f.next_entry >= f.entries.size()) {
        IoStatus(ctx.r7.u32, kNoMoreFiles, 0);
        return Ret(ctx, kNoMoreFiles);
    }
    const std::string& name = f.entries[f.next_entry++];
    struct stat st{};
    stat((f.path + "/" + name).c_str(), &st);
    const uint32_t need = 64 + uint32_t(name.size());
    if (need > length) { f.next_entry--; IoStatus(ctx.r7.u32, 0xC0000023, 0); return Ret(ctx, 0xC0000023); }  // buffer too small
    memset(Ptr<void>(out), 0, need);
    Store32(out + 0, 0);  // single entry per call
    Store64(out + 40, uint64_t(st.st_size));
    Store64(out + 48, uint64_t(st.st_size));
    Store32(out + 56, S_ISDIR(st.st_mode) ? 0x10 : 0x80);
    Store32(out + 60, uint32_t(name.size()));
    memcpy(Ptr<char>(out + 64), name.data(), name.size());
    IoStatus(ctx.r7.u32, kStatusSuccess, need);
    Ret(ctx, kStatusSuccess);
}
