// Host program: maps the guest space, loads the plain PE the player prepared, starts the recompiled entry point.
// GPL v3, see ../../LICENSE.
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <chrono>
#include "xma.h"
#include <iterator>
#include <vector>

#include "guest.h"
#include "host.h"
#include "menu.h"

PPC_EXTERN_FUNC(_xstart);

namespace tov { extern std::string g_data_root, g_cache_root; extern uint32_t g_game_region, g_language; }

int main(int argc, char** argv) {
    const char* pe_path = nullptr;
    const char* data = nullptr;
    for (int i = 1; i < argc; ++i)
        if (!strcmp(argv[i], "--pe") && i + 1 < argc) pe_path = argv[++i];
        else if (!strcmp(argv[i], "--data") && i + 1 < argc) data = argv[++i];
        else if (!strcmp(argv[i], "--config") && i + 1 < argc) tov::menu::SetConfigDir(argv[++i]);
        else if (!strcmp(argv[i], "--region") && i + 1 < argc) tov::g_game_region = uint32_t(strtoul(argv[++i], nullptr, 0));
        else if (!strcmp(argv[i], "--language") && i + 1 < argc) tov::g_language = uint32_t(strtoul(argv[++i], nullptr, 0));
    if (!pe_path) {
        fprintf(stderr, "usage: tov --pe <default.pe> [--data <extracted disc data directory>] [--config <settings directory>] [--region <XEX region flags>] [--language <X_LANGUAGE>]\n");
        return 2;
    }
    tov::host::Init();
    tov::g_log = getenv("TOV_LOG") != nullptr;
    if (data) tov::g_data_root = data;
    tov::g_cache_root = getenv("TOV_CACHE") ? getenv("TOV_CACHE") : tov::host::DefaultCacheRoot();
    std::error_code ec;
    std::filesystem::create_directories(tov::g_cache_root, ec);
    if (ec) {
        fprintf(stderr, "cannot create %s: %s\n", tov::g_cache_root.c_str(), ec.message().c_str());
        return 1;
    }

    std::ifstream f(pe_path, std::ios::binary);
    const std::vector<uint8_t> pe((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (pe.empty()) {
        fprintf(stderr, "cannot read %s\n", pe_path);
        return 1;
    }
    if (!tov::MapGuestMemory() || !tov::LoadImage(pe.data(), pe.size())) return 1;
    tov::xma::Init();

    tov::host::InstallFaultHandler(tov::g_base);

    tov::Log("starting at the entry point\n");
    try {
        const uint32_t result = tov::CallGuest(_xstart);
        tov::Log("guest returned 0x%x\n", result);
    } catch (const tov::host::ThreadExit&) {
        // The entry thread ended itself: the game goes on in its other threads.
        for (;;) std::this_thread::sleep_for(std::chrono::hours(1));
    }
    return 0;
}
