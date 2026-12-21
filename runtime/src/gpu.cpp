// Xenos command processor: reads the ring buffer the game fills, interprets PM4 packets, keeps the register file and
// completes fences. Rendering is attached in renderer.cpp. GPL v3, see ../../LICENSE.
#include "gpu.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <thread>

#include "guest.h"

namespace tov::gpu {
namespace {

uint32_t g_ring = 0, g_ring_dwords = 0, g_writeback = 0;
std::atomic<bool> g_started{false};
std::atomic<uint64_t> g_swaps{0};
uint32_t g_rptr = 0;               // read index in dwords
uint32_t g_regs[0x6000] = {};      // Xenos register file, written by type-0 packets and SET_CONSTANT
std::map<uint32_t, uint64_t> g_opcode_counts;

enum Pm4 : uint32_t {
    kNop = 0x10, kMeInit = 0x48, kIndirectBuffer = 0x3F, kIndirectBufferPfd = 0x37, kWaitRegMem = 0x3C, kRegRmw = 0x21,
    kCondWrite = 0x45, kEventWrite = 0x46, kEventWriteShd = 0x58, kEventWriteExt = 0x5A, kDrawIndx = 0x22,
    kDrawIndx2 = 0x36, kSetConstant = 0x2D, kSetConstant2 = 0x55, kSetShaderConstants = 0x56, kLoadAluConstant = 0x2F,
    kImLoad = 0x27, kImLoadImmediate = 0x2B, kInvalidateState = 0x3B, kMemWrite = 0x3D, kCondExec = 0x44,
    kCondRegExec = 0x47, kVizQuery = 0x23, kSetBinMaskLo = 0x60, kSetBinMaskHi = 0x61, kSetBinSelectLo = 0x62,
    kSetBinSelectHi = 0x63, kXeSwap = 0x64,
};

inline uint32_t Phys(uint32_t addr) { return addr & 0x1FFFFFFF; }
// Guest pointer for a physical address given to the GPU (cached alias).
inline uint32_t FromPhys(uint32_t phys) { return 0xA0000000u | (phys & 0x1FFFFFFF); }

uint32_t Rd(uint32_t index) { return Load32(g_ring + 4 * (index % g_ring_dwords)); }

void WriteRegisters(uint32_t first, const uint32_t* words, uint32_t count, bool one_reg) {
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t r = (one_reg ? first : first + i) & 0x5FFF;
        g_regs[r] = Be32(words[i]);
    }
}

// Executes `count` dwords starting at guest address `base` (a primary ring window or an indirect buffer).
// `ring` = true when `base` is the ring: reads wrap.
void ExecutePackets(uint32_t base, uint32_t dwords, bool ring);

void ExecuteType3(uint32_t opcode, const uint32_t* body, uint32_t count) {
    auto w = [&](uint32_t i) { return Be32(body[i]); };
    g_opcode_counts[opcode]++;
    switch (opcode) {
        case kIndirectBuffer:
        case kIndirectBufferPfd:
            ExecutePackets(FromPhys(w(0)), w(1) & 0xFFFFF, false);
            break;
        case kMemWrite: {  // address (low 2 bits swap mode), data...
            const uint32_t addr = FromPhys(w(0) & ~3u);
            for (uint32_t i = 1; i < count; ++i) Store32(addr + 4 * (i - 1), w(i));
            break;
        }
        case kEventWriteShd: {  // initiator, address, value: a fence the game polls
            const uint32_t addr = FromPhys(w(1) & ~3u);
            const uint32_t value = w(2);
            Store32(addr, value);
            Log("fence 0x%08x <- 0x%08x\n", addr, value);
            break;
        }
        case kWaitRegMem: {  // flags, address, reference, mask, wait: condition is checked once (the CP is serial)
            break;
        }
        case kSetConstant:
        case kSetConstant2: {  // offset + data: constants live in the register file at fixed bases
            const uint32_t offset = w(0);
            for (uint32_t i = 1; i < count; ++i) g_regs[(0x4000 + (offset & 0xFFFF) + i - 1) % 0x6000] = w(i);
            break;
        }
        case kXeSwap: {  // 'SWAP', front buffer pointer, width, height
            if (w(0) == 0x4C4F5753) {
                g_swaps.fetch_add(1);
                Log("swap %llu front 0x%08x %ux%u\n", (unsigned long long)g_swaps.load(), w(1), w(2), w(3));
            }
            break;
        }
        case kImLoad: {  // type|start, address|size: shader microcode upload (type 0 pixel, 1 vertex)
            if (g_swaps.load() == 0) Log("IM_LOAD word0 0x%08x word1 0x%08x\n", w(0), w(1));
            break;
        }
        case kDrawIndx:
        case kDrawIndx2: {
            if (g_swaps.load() == 0) {
                const uint32_t info = opcode == kDrawIndx ? w(2) : w(1);
                Log("draw op 0x%02x prim %u count %u regs: VGT_DRAW_INITIATOR 0x%08x PA_SC_WINDOW 0x%08x\n", opcode,
                    info & 0x3F, info >> 16, info, g_regs[0x2081]);
            }
            break;
        }
        default:
            break;  // other state packets are parsed but not executed yet
    }
}

void ExecutePackets(uint32_t base, uint32_t dwords, bool ring) {
    uint32_t i = 0;
    auto rd = [&](uint32_t k) { return Load32(base + 4 * (ring ? (k % g_ring_dwords) : k)); };
    while (i < dwords) {
        const uint32_t hdr = rd(i);
        const uint32_t type = hdr >> 30;
        if (type == 2) { ++i; continue; }  // NOP
        if (type == 0) {
            const uint32_t count = ((hdr >> 16) & 0x3FFF) + 1;
            uint32_t tmp[0x4000];
            for (uint32_t k = 0; k < count && k < 0x4000; ++k) tmp[k] = Be32(rd(i + 1 + k));
            // WriteRegisters expects guest (big-endian) words
            uint32_t be[0x4000];
            for (uint32_t k = 0; k < count && k < 0x4000; ++k) be[k] = Be32(tmp[k]);
            WriteRegisters(hdr & 0x7FFF, be, count, (hdr >> 15) & 1);
            i += 1 + count;
        } else if (type == 1) {
            g_regs[hdr & 0x7FF] = rd(i + 1);
            g_regs[(hdr >> 11) & 0x7FF] = rd(i + 2);
            i += 3;
        } else {
            const uint32_t count = ((hdr >> 16) & 0x3FFF) + 1;
            const uint32_t opcode = (hdr >> 8) & 0x7F;
            uint32_t body[0x4000];
            for (uint32_t k = 0; k < count && k < 0x4000; ++k) body[k] = Be32(rd(i + 1 + k));  // keep guest byte order
            ExecuteType3(opcode, body, count);
            i += 1 + count;
        }
    }
}

void Run() {
    uint64_t idle = 0;
    auto last_stats = std::chrono::steady_clock::now();
    for (;;) {
        if (g_log && std::chrono::steady_clock::now() - last_stats > std::chrono::seconds(3)) {
            last_stats = std::chrono::steady_clock::now();
            fprintf(stderr, "[gpu] rptr %u swaps %llu; packets:", g_rptr, (unsigned long long)g_swaps.load());
            for (auto& [op, n] : g_opcode_counts) fprintf(stderr, " 0x%02x:%llu", op, (unsigned long long)n);
            fprintf(stderr, "\n");
        }
        const uint32_t wptr = Load32(kWptrRegister) % g_ring_dwords;
        if (g_rptr == wptr) {
            if (g_writeback) Store32(g_writeback, g_rptr);
            std::this_thread::sleep_for(std::chrono::microseconds(idle++ < 200 ? 50 : 500));
            continue;
        }
        idle = 0;
        // Consume [rptr, wptr) with wrap handled by index modulo.
        const uint32_t n = (wptr + g_ring_dwords - g_rptr) % g_ring_dwords;
        ExecutePackets(g_ring + 4 * g_rptr, n, true);
        g_rptr = wptr;
        if (g_writeback) Store32(g_writeback, g_rptr);
    }
}

}  // namespace

void InitializeRingBuffer(uint32_t guest_base, uint32_t size_log2) {
    g_ring = guest_base;
    g_ring_dwords = (1u << size_log2) / 4;
    g_rptr = 0;
    Log("ring buffer at 0x%08x, %u dwords\n", g_ring, g_ring_dwords);
}

void EnableWriteBack(uint32_t guest_ptr) { g_writeback = guest_ptr; }

void Start() {
    if (g_started.exchange(true) || !g_ring) return;
    std::thread(Run).detach();
}

uint64_t SwapCount() { return g_swaps.load(); }

}  // namespace tov::gpu
