// Host program: maps the guest space, loads the plain PE the player prepared, starts the recompiled entry point.
// GPL v3, see ../../LICENSE.
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include "xma.h"
#include <iterator>
#include <vector>

#include <csignal>
#include <unistd.h>

#include "guest.h"

PPC_EXTERN_FUNC(_xstart);

namespace tov { extern std::string g_data_root, g_cache_root; extern uint32_t g_game_region, g_language; }

static void OnFault(int sig, siginfo_t* info, void*) {
    const uint8_t* addr = static_cast<const uint8_t*>(info->si_addr);
    char buf[160];
    int n;
    if (addr >= tov::g_base && addr < tov::g_base + 0x100000000ull)
        n = snprintf(buf, sizeof buf, "[tov] fatal signal %d: guest address 0x%08llx\n", sig, (unsigned long long)(addr - tov::g_base));
    else
        n = snprintf(buf, sizeof buf, "[tov] fatal signal %d: host address %p\n", sig, (const void*)addr);
    (void)!write(2, buf, n);
    _exit(139);
}

int main(int argc, char** argv) {
    const char* pe_path = nullptr;
    const char* data = nullptr;
    for (int i = 1; i < argc; ++i)
        if (!strcmp(argv[i], "--pe") && i + 1 < argc) pe_path = argv[++i];
        else if (!strcmp(argv[i], "--data") && i + 1 < argc) data = argv[++i];
        else if (!strcmp(argv[i], "--region") && i + 1 < argc) tov::g_game_region = uint32_t(strtoul(argv[++i], nullptr, 0));
        else if (!strcmp(argv[i], "--language") && i + 1 < argc) tov::g_language = uint32_t(strtoul(argv[++i], nullptr, 0));
    if (!pe_path) {
        fprintf(stderr, "usage: tov --pe <default.pe> [--data <extracted disc data directory>] [--region <XEX region flags>] [--language <X_LANGUAGE>]\n");
        return 2;
    }
    tov::g_log = getenv("TOV_LOG") != nullptr;
    if (data) tov::g_data_root = data;
    tov::g_cache_root = getenv("TOV_CACHE") ? getenv("TOV_CACHE") : "/var/tmp/tov-save/cache";
    std::string mk = "mkdir -p '" + tov::g_cache_root + "'";
    if (system(mk.c_str()) != 0) return 1;

    std::ifstream f(pe_path, std::ios::binary);
    const std::vector<uint8_t> pe((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (pe.empty()) {
        fprintf(stderr, "cannot read %s\n", pe_path);
        return 1;
    }
    if (!tov::MapGuestMemory() || !tov::LoadImage(pe.data(), pe.size())) return 1;
    tov::xma::Init();

    struct sigaction sa{};
    sa.sa_sigaction = OnFault;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, nullptr);
    sigaction(SIGBUS, &sa, nullptr);

    tov::Log("starting at the entry point\n");
    const uint32_t result = tov::CallGuest(_xstart);
    tov::Log("guest returned 0x%x\n", result);
    return 0;
}
