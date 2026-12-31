// Xenos command processor: executes the PM4 packets of the ring buffer the game fills (register writes, constants,
// shader loads, fences, interrupts, swaps) and hands draws, resolves and swaps to the renderer. The packet semantics
// follow Xenia's command processor (BSD 3-clause, third_party/xenia/LICENSE). GPL v3, see ../../LICENSE.
#include "gpu.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>

#include "gpu_shader.h"
#include "gpu_state.h"
#include "guest.h"
#include "renderer.h"

namespace tov::gpu {

uint32_t g_regs[kRegisterCount] = {};

namespace {

using namespace xe::gpu;

uint32_t g_ring = 0, g_ring_dwords = 0, g_writeback = 0;
std::atomic<bool> g_started{false};
std::atomic<uint64_t> g_swaps{0};
uint32_t g_rptr = 0;
// What the command processor is doing, for the stall report (TOV_GPU_STALL_SECONDS): 0 idle, 1 executing, 2 inside WAIT_REG_MEM.
std::atomic<int> g_cp_state{0};
std::atomic<uint32_t> g_dropped_packets{0};
// The last command-processor events (IB executed, fence written, kick), kept cheaply for the stall report.
struct HistoryEntry { char kind; uint32_t a, b, c; };
HistoryEntry g_history[256];
std::atomic<uint32_t> g_history_pos{0};
void Remember(char kind, uint32_t a, uint32_t b = 0, uint32_t c = 0) { g_history[g_history_pos.fetch_add(1) % 256] = {kind, a, b, c}; }
std::atomic<uint32_t> g_last_fence_addr{0}, g_last_fence_value{0}, g_last_ib{0}, g_last_kick_wptr{0};
uint32_t g_interrupt_fn = 0, g_interrupt_user = 0;
uint64_t g_bin_mask = 0xFFFFFFFFFFFFFFFFull, g_bin_select = 0xFFFFFFFFFFFFFFFFull;

std::unordered_map<uint64_t, std::unique_ptr<TranslatedShader>> g_shaders;  // by ucode hash and type
const TranslatedShader* g_vertex_shader = nullptr;
const TranslatedShader* g_pixel_shader = nullptr;

inline uint32_t Swap32(uint32_t v) { return __builtin_bswap32(v); }

// A reader over guest packet memory: the primary ring (wraps) or an indirect buffer (linear).
struct Stream {
    uint32_t base;  // guest address
    uint32_t capacity;  // dwords (ring only)
    bool ring;
    uint32_t pos, end;  // dword indices; for the ring both are taken modulo capacity
    uint32_t Remaining() const { return ring ? (end + capacity - pos) % capacity : end - pos; }
    uint32_t Read() {
        const uint32_t v = Load32(base + 4 * (ring ? pos % capacity : pos));
        ++pos;
        return v;
    }
    void Skip(uint32_t n) { pos += n; }
};

void WriteRegister(uint32_t index, uint32_t value) {
    if (index >= kRegisterCount) return;
    static const bool reglog = getenv("TOV_GPU_REGLOG") != nullptr;
    if (reglog && index >= 0x4000 && index < 0x4010) Log("reg %04x <- %08x (swap %llu)\n", index, value, (unsigned long long)g_swaps.load());
    g_regs[index] = value;
    if (index >= XE_GPU_REG_SCRATCH_REG0 && index <= XE_GPU_REG_SCRATCH_REG7) {
        const uint32_t reg = index - XE_GPU_REG_SCRATCH_REG0;
        if ((1u << reg) & g_regs[XE_GPU_REG_SCRATCH_UMSK]) renderer::ForgetVertexUploads(), Store32(GpuAddr(g_regs[XE_GPU_REG_SCRATCH_ADDR]) + reg * 4, value), NotifyProgress();
    } else if (index == XE_GPU_REG_COHER_STATUS_HOST) {
        g_regs[index] |= 0x80000000u;
        renderer::ForgetVertexUploads();  // the title asks for a cache flush: vertex memory changed
    }
}

// Stores a 32-bit value the way the GPU writes it to memory with the given endian mode.
void GpuStore(uint32_t address_with_endian, uint32_t value) {
    const auto endian = static_cast<xenos::Endian>(address_with_endian & 3);
    if (((address_with_endian & 0x1FFFFFFC) >> 6) == (0x0d022000u >> 6))
        Log("GpuStore 0x%08x endian %u value 0x%08x\n", address_with_endian, unsigned(endian), value);
    renderer::ForgetVertexUploads();
    Store32(GpuAddr(address_with_endian & ~3u), Swap32(xenos::GpuSwap(value, endian)));
    NotifyProgress();
}
uint32_t GpuLoad(uint32_t address_with_endian) {
    const auto endian = static_cast<xenos::Endian>(address_with_endian & 3);
    return xenos::GpuSwap(Swap32(Load32(GpuAddr(address_with_endian & ~3u))), endian);
}

const TranslatedShader* LoadShader(uint32_t type, uint32_t guest, uint32_t dwords) {
    std::vector<uint32_t> raw(dwords);
    for (uint32_t i = 0; i < dwords; ++i) raw[i] = Swap32(Load32(guest + 4 * i));  // guest order for the Xenia parser
    uint64_t h = 1469598103934665603ull ^ type;
    for (uint32_t w : raw) h = (h ^ w) * 1099511628211ull;
    auto it = g_shaders.find(h);
    if (it == g_shaders.end()) {
        auto t = TranslateShader(type, raw.data(), dwords);
        if (!t) Log("shader 0x%016llx (%s, %u dwords) could not be translated\n", (unsigned long long)h, type ? "pixel" : "vertex", dwords);
        else if (const char* dir = getenv("TOV_GPU_DUMP")) {
            char path[512];
            snprintf(path, sizeof(path), "%s/%s_%016llx.glsl", dir, type ? "ps" : "vs", (unsigned long long)t->hash);
            if (FILE* f = fopen(path, "w")) { fwrite(t->glsl.data(), 1, t->glsl.size(), f); fclose(f); }
            snprintf(path, sizeof(path), "%s/%s_%016llx.txt", dir, type ? "ps" : "vs", (unsigned long long)t->hash);
            if (FILE* f = fopen(path, "w")) { fwrite(t->disassembly.data(), 1, t->disassembly.size(), f); fclose(f); }
        }
        it = g_shaders.emplace(h, std::move(t)).first;
    }
    return it->second.get();
}

void ExecuteStream(Stream& s);

void IssueDraw(uint32_t prim_type, uint32_t num_indices, const renderer::IndexBuffer* index) {
    const auto mode = Reg<reg::RB_MODECONTROL>(XE_GPU_REG_RB_MODECONTROL);
    if (mode.edram_mode == xenos::EdramMode::kCopy) {
        renderer::Resolve();
        return;
    }
    if (!g_vertex_shader || !g_pixel_shader) return;
    renderer::Draw(g_vertex_shader, g_pixel_shader, prim_type, num_indices, index);
}

bool Compare(uint32_t func, uint32_t value, uint32_t mask, uint32_t ref) {
    value &= mask;
    switch (func & 7) {
        case 0: return false;
        case 1: return value < ref;
        case 2: return value <= ref;
        case 3: return value == ref;
        case 4: return value != ref;
        case 5: return value >= ref;
        case 6: return value > ref;
        default: return true;
    }
}

uint32_t ConstantBase(uint32_t type) {
    switch (type) {
        case 0: return 0x4000;
        case 1: return 0x4800;
        case 2: return 0x4900;
        case 3: return 0x4908;
        case 4: return 0x2000;
        default: return 0;
    }
}

void ExecuteType3(Stream& s, uint32_t packet) {
    const uint32_t opcode = (packet >> 8) & 0x7F;
    const uint32_t count = ((packet >> 16) & 0x3FFF) + 1;
    if (s.Remaining() < count) {
        Log("CP dropped a type-3 packet: opcode 0x%02x needs %u dwords, %u left (%s, pos %u, end %u, header 0x%08x)\n", opcode, count, s.Remaining(),
            s.ring ? "ring" : "indirect", s.pos, s.end, packet);
        ++g_dropped_packets;
        s.pos = s.end;
        return;
    }
    const uint32_t body_end = s.pos + count;
    if (packet & 1) {
        const bool pass = (g_bin_select & g_bin_mask) != 0;
        if (getenv("TOV_GPU_BINLOG") && (opcode == xenos::PM4_DRAW_INDX || opcode == xenos::PM4_DRAW_INDX_2))
            fprintf(stderr, "[bin] draw select %016llx mask %016llx -> %s\n", (unsigned long long)g_bin_select, (unsigned long long)g_bin_mask, pass ? "run" : "skip");
        if (!pass || opcode == xenos::PM4_XE_SWAP) {
            s.pos = body_end;
            return;
        }
    }
    switch (opcode) {
        case xenos::PM4_INDIRECT_BUFFER:
        case xenos::PM4_INDIRECT_BUFFER_PFD: {
            const uint32_t ptr = s.Read();
            const uint32_t len = s.Read() & 0xFFFFF;
            if (getenv("TOV_GPU_IBLOG")) Log("IB 0x%08x len %u\n", ptr, len);
            static const bool fencelog = getenv("TOV_GPU_FENCELOG") != nullptr;
            if (fencelog && s.ring) fprintf(stderr, "[gpu] IB 0x%08x len %u rptr %u\n", ptr, len, s.pos);
            g_last_ib = ptr;
            Remember('I', ptr, len, s.pos);
            // TOV_GPU_IB_LAG_US=N: sleep N microseconds before every indirect buffer, to make the GPU the slow side (what a screenshot does to a frame).
            static const uint32_t lag_us = getenv("TOV_GPU_IB_LAG_US") ? uint32_t(atoi(getenv("TOV_GPU_IB_LAG_US"))) : 0;
            if (lag_us) std::this_thread::sleep_for(std::chrono::microseconds(lag_us));
            Stream ib{GpuAddr(ptr), 0, false, 0, len};
            ExecuteStream(ib);
        } break;
        case xenos::PM4_WAIT_REG_MEM: {
            const uint32_t info = s.Read(), addr = s.Read(), ref = s.Read(), mask = s.Read(), wait = s.Read();
            const bool memory = (info & 0x10) != 0;
            renderer::ForgetVertexUploads();
            g_cp_state = 2;
            for (uint32_t spins = 0;; ++spins) {
                uint32_t value;
                if (memory) {
                    value = GpuLoad(addr);
                } else {
                    if (addr == XE_GPU_REG_COHER_STATUS_HOST) g_regs[addr] = 0;
                    value = addr < kRegisterCount ? g_regs[addr] : 0;
                }
                if (Compare(info, value, mask, ref)) { g_cp_state = 1; break; }
                if (spins == 500) {
                    Log("WAIT_REG_MEM stuck: info 0x%x addr 0x%x ref 0x%x mask 0x%x value 0x%x (stream %s pos %u)\n", info, addr, ref, mask, value,
                        s.ring ? "ring" : "indirect", s.pos);
                    for (int i = -12; i < 12; ++i)
                        Log("  [%d] %08x\n", i, Load32(s.base + 4 * (s.ring ? (s.pos + g_ring_dwords + i) % g_ring_dwords : s.pos + i)));
                    // The driver's interrupt handshake lives in the scratch registers and their write-back words: show both sides.
                    {
                        const uint32_t sa = GpuAddr(g_regs[XE_GPU_REG_SCRATCH_ADDR]);
                        Log("  scratch umsk %08x addr %08x regs 578..57d: %x %x %x %x %x %x; memory: %08x %08x %08x %08x %08x %08x\n", g_regs[XE_GPU_REG_SCRATCH_UMSK],
                            g_regs[XE_GPU_REG_SCRATCH_ADDR], g_regs[0x578], g_regs[0x579], g_regs[0x57A], g_regs[0x57B], g_regs[0x57C], g_regs[0x57D], Load32(sa), Load32(sa + 4),
                            Load32(sa + 8), Load32(sa + 12), Load32(sa + 16), Load32(sa + 20));
                    }
                }
                std::this_thread::sleep_for(std::chrono::microseconds(wait >= 0x100 ? 1000 : 20));
            }
        } break;
        case xenos::PM4_REG_RMW: {
            const uint32_t info = s.Read(), and_mask = s.Read(), or_mask = s.Read();
            uint32_t v = g_regs[(info & 0x1FFF) % kRegisterCount];
            v &= (info >> 31) & 1 ? g_regs[(and_mask & 0x1FFF) % kRegisterCount] : and_mask;
            v |= (info >> 30) & 1 ? g_regs[(or_mask & 0x1FFF) % kRegisterCount] : or_mask;
            WriteRegister(info & 0x1FFF, v);
        } break;
        case xenos::PM4_REG_TO_MEM: {
            const uint32_t reg = s.Read(), addr = s.Read();
            static const bool pktlog = getenv("TOV_GPU_PKTLOG") != nullptr;
            if (pktlog) Log("REG_TO_MEM reg 0x%x -> 0x%08x value 0x%x\n", reg, addr, reg < kRegisterCount ? g_regs[reg] : 0);
            GpuStore(addr, reg < kRegisterCount ? g_regs[reg] : 0);
        } break;
        case xenos::PM4_MEM_WRITE: {
            uint32_t addr = s.Read();
            for (uint32_t i = 0; i + 1 < count; ++i, addr += 4) GpuStore(addr, s.Read());
        } break;
        case xenos::PM4_COND_WRITE: {
            const uint32_t info = s.Read(), poll = s.Read(), ref = s.Read(), mask = s.Read(), waddr = s.Read(), wdata = s.Read();
            const uint32_t value = (info & 0x10) ? GpuLoad(poll) : (poll < kRegisterCount ? g_regs[poll] : 0);
            if (Compare(info, value, mask, ref)) {
                if (info & 0x100) GpuStore(waddr, wdata);
                else WriteRegister(waddr, wdata);
            }
        } break;
        case xenos::PM4_EVENT_WRITE: {
            WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, s.Read() & 0x3F);
        } break;
        case xenos::PM4_EVENT_WRITE_SHD: {
            const uint32_t initiator = s.Read(), address = s.Read(), value = s.Read();
            WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, initiator & 0x3F);
            static const bool pktlog = getenv("TOV_GPU_PKTLOG") != nullptr;
            if (pktlog) Log("EVENT_WRITE_SHD init 0x%x addr 0x%08x value 0x%x\n", initiator, address, value);
            static const bool fencelog = getenv("TOV_GPU_FENCELOG") != nullptr;
            if (fencelog) fprintf(stderr, "[gpu] EVENT_WRITE_SHD init 0x%x addr 0x%08x value 0x%08x\n", initiator, address, value);
            if (!((initiator >> 31) & 1)) { g_last_fence_addr = address; g_last_fence_value = value; }
            Remember((initiator >> 31) & 1 ? 'S' : 'F', address, value, s.ring ? s.pos : ~0u);
            GpuStore(address, (initiator >> 31) & 1 ? uint32_t(g_swaps.load()) : value);
        } break;
        case xenos::PM4_EVENT_WRITE_EXT: {
            const uint32_t initiator = s.Read(), address = s.Read();
            WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, initiator & 0x3F);
            const uint16_t extents[6] = {0, uint16_t(xenos::kTexture2DCubeMaxWidthHeight >> 3), 0,
                                         uint16_t(xenos::kTexture2DCubeMaxWidthHeight >> 3), 0, 1};
            const uint32_t a = GpuAddr(address & ~3u);
            for (int i = 0; i < 6; ++i) {  // Endian::k8in16: guest big-endian halfwords
                Ptr<uint8_t>(a)[i * 2] = uint8_t(extents[i] >> 8);
                Ptr<uint8_t>(a)[i * 2 + 1] = uint8_t(extents[i]);
            }
        } break;
        case xenos::PM4_EVENT_WRITE_ZPD: {
            WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, s.Read() & 0x3F);
        } break;
        case xenos::PM4_DRAW_INDX:
        case xenos::PM4_DRAW_INDX_2: {
            uint32_t remaining = count;
            if (opcode == xenos::PM4_DRAW_INDX) { s.Read(); --remaining; }  // viz query condition
            reg::VGT_DRAW_INITIATOR init;
            init.value = s.Read();
            --remaining;
            WriteRegister(XE_GPU_REG_VGT_DRAW_INITIATOR, init.value);
            renderer::IndexBuffer ib{};
            bool indexed = false, ok = true;
            switch (init.source_select) {
                case xenos::SourceSelect::kDMA: {
                    indexed = true;
                    const uint32_t dma_base = s.Read();
                    reg::VGT_DMA_SIZE dma_size;
                    dma_size.value = s.Read();
                    remaining -= 2;
                    WriteRegister(XE_GPU_REG_VGT_DMA_BASE, dma_base);
                    WriteRegister(XE_GPU_REG_VGT_DMA_SIZE, dma_size.value);
                    const uint32_t bytes = init.index_size == xenos::IndexFormat::kInt16 ? 2 : 4;
                    ib.guest_base = dma_base & ~(bytes - 1);
                    ib.endian = uint32_t(dma_size.swap_mode);
                    ib.is_32bit = bytes == 4;
                    ib.length = dma_size.num_words * bytes;
                    ib.count = init.num_indices;
                } break;
                case xenos::SourceSelect::kAutoIndex: break;
                default: ok = false; break;  // immediate indices are not used by the game so far
            }
            s.pos = body_end;
            if (ok) IssueDraw(uint32_t(init.prim_type), init.num_indices, indexed ? &ib : nullptr);
        } break;
        case xenos::PM4_SET_CONSTANT: {
            const uint32_t off = s.Read();
            uint32_t index = (off & 0x7FF) + ConstantBase((off >> 16) & 0xFF);
            for (uint32_t i = 1; i < count; ++i, ++index) WriteRegister(index, s.Read());
        } break;
        case xenos::PM4_SET_CONSTANT2:
        case xenos::PM4_SET_SHADER_CONSTANTS: {
            uint32_t index = s.Read() & 0xFFFF;
            for (uint32_t i = 1; i < count; ++i, ++index) WriteRegister(index, s.Read());
        } break;
        case xenos::PM4_LOAD_ALU_CONSTANT: {
            const uint32_t address = s.Read() & 0x3FFFFFFF;
            const uint32_t off = s.Read();
            const uint32_t size = s.Read() & 0xFFF;
            uint32_t index = (off & 0x7FF) + ConstantBase((off >> 16) & 0xFF);
            for (uint32_t i = 0; i < size; ++i, ++index) WriteRegister(index, Load32(GpuAddr(address) + 4 * i));
        } break;
        case xenos::PM4_IM_LOAD: {
            const uint32_t addr_type = s.Read();
            const uint32_t start_size = s.Read();
            const uint32_t type = addr_type & 3;
            const uint32_t dwords = start_size & 0xFFFF;
            const TranslatedShader* sh = LoadShader(type, GpuAddr(addr_type & ~3u), dwords);
            (type == 0 ? g_vertex_shader : g_pixel_shader) = sh;
        } break;
        case xenos::PM4_IM_LOAD_IMMEDIATE: {
            const uint32_t type = s.Read();
            const uint32_t start_size = s.Read();
            const uint32_t dwords = start_size & 0xFFFF;
            const uint32_t at = s.base + 4 * (s.ring ? s.pos % s.capacity : s.pos);
            const TranslatedShader* sh = LoadShader(type & 3, at, dwords);
            (type == 0 ? g_vertex_shader : g_pixel_shader) = sh;
            s.pos += dwords;
        } break;
        case xenos::PM4_VIZ_QUERY: {
            const uint32_t d = s.Read();
            const uint32_t id = d & 0x3F;
            if (d & 0x100) {
                if (id < 32) g_regs[XE_GPU_REG_PA_SC_VIZ_QUERY_STATUS_0] |= 1u << id;
                else g_regs[XE_GPU_REG_PA_SC_VIZ_QUERY_STATUS_1] |= 1u << (id - 32);
            }
        } break;
        case xenos::PM4_SET_BIN_MASK_LO: g_bin_mask = (g_bin_mask & 0xFFFFFFFF00000000ull) | s.Read(); break;
        case xenos::PM4_SET_BIN_MASK_HI: g_bin_mask = (g_bin_mask & 0xFFFFFFFFull) | (uint64_t(s.Read()) << 32); break;
        case xenos::PM4_SET_BIN_SELECT_LO: g_bin_select = (g_bin_select & 0xFFFFFFFF00000000ull) | s.Read(); break;
        case xenos::PM4_SET_BIN_SELECT_HI: g_bin_select = (g_bin_select & 0xFFFFFFFFull) | (uint64_t(s.Read()) << 32); break;
        case xenos::PM4_SET_BIN_MASK: { const uint64_t hi = s.Read(); g_bin_mask = (hi << 32) | s.Read(); } break;
        case xenos::PM4_SET_BIN_SELECT: { const uint64_t hi = s.Read(); g_bin_select = (hi << 32) | s.Read(); } break;
        case xenos::PM4_INTERRUPT: {
            const uint32_t mask = s.Read();
            renderer::ForgetVertexUploads();
            Log("INTERRUPT mask 0x%x fn 0x%08x scratch regs 578=%x 57c=%x 57d=%x umsk=%x addr=%x\n", mask, g_interrupt_fn, g_regs[0x578], g_regs[0x57C], g_regs[0x57D], g_regs[XE_GPU_REG_SCRATCH_UMSK], g_regs[XE_GPU_REG_SCRATCH_ADDR]);
            for (int n = 0; n < 6; ++n)
                if ((mask & (1u << n)) && g_interrupt_fn) {
                    if (PPCFunc* fn = FunctionAt(g_interrupt_fn)) RunInterrupt(fn, 1, g_interrupt_user, n);
                }
            NotifyProgress();
        } break;
        case xenos::PM4_XE_SWAP: {
            const uint32_t magic = s.Read();
            const uint32_t front = s.Read(), w = s.Read(), h = s.Read();
            if (magic == xenos::kSwapSignature) {
                renderer::Swap(front, w, h);
                const uint64_t n = g_swaps.fetch_add(1) + 1;
                static auto next = std::chrono::steady_clock::now();
                next += std::chrono::microseconds(16667);  // 60 Hz presentation
                const auto now = std::chrono::steady_clock::now();
                if (next > now) std::this_thread::sleep_until(next);
                else if (now - next > std::chrono::milliseconds(100)) next = now;
                if (n <= 5 || n % 120 == 0) Log("swap %llu front 0x%08x %ux%u\n", (unsigned long long)n, front, w, h);
            }
        } break;
        default:
            break;  // ME_INIT, NOP, WAIT_FOR_IDLE, CONTEXT_UPDATE, INVALIDATE_STATE ... carry nothing the host needs
    }
    s.pos = body_end;
}

void ExecuteStream(Stream& s) {
    static const bool pktlog = getenv("TOV_GPU_PKTLOG") != nullptr;
    while (s.Remaining() > 0) {
        const uint32_t packet = s.Read();
        if (packet == 0) continue;
        if (pktlog && g_swaps.load() == 150 && packet >> 30 != 2) {
            if (packet >> 30 == 3) Log("pkt3 op %02x count %u%s\n", (packet >> 8) & 0x7F, ((packet >> 16) & 0x3FFF) + 1, "");
            else if (packet >> 30 == 0) Log("pkt0 reg %04x count %u%s\n", packet & 0x7FFF, ((packet >> 16) & 0x3FFF) + 1, (packet >> 15) & 1 ? " (one reg)" : "");
            else Log("pkt1\n");
        }
        switch (packet >> 30) {
            case 0: {
                const uint32_t count = ((packet >> 16) & 0x3FFF) + 1;
                if (s.Remaining() < count) {
                    Log("CP dropped a type-0 packet: %u dwords needed, %u left (%s, pos %u, end %u, header 0x%08x)\n", count, s.Remaining(),
                        s.ring ? "ring" : "indirect", s.pos, s.end, packet);
                    ++g_dropped_packets;
                    s.pos = s.end;
                    return;
                }
                const uint32_t base = packet & 0x7FFF;
                const bool one = (packet >> 15) & 1;
                for (uint32_t m = 0; m < count; ++m) WriteRegister(one ? base : base + m, s.Read());
            } break;
            case 1: {
                Log("CP type-1 packet 0x%08x (%s, pos %u)\n", packet, s.ring ? "ring" : "indirect", s.pos);
                const uint32_t r1 = packet & 0x7FF, r2 = (packet >> 11) & 0x7FF;
                WriteRegister(r1, s.Read());
                WriteRegister(r2, s.Read());
            } break;
            case 2: break;
            default: ExecuteType3(s, packet); break;
        }
    }
}

void Run() {
    for (;;) {
        const uint32_t wptr = Load32(kWptrRegister) % g_ring_dwords;
        if (g_rptr == wptr) {
            static const bool pktlog = getenv("TOV_GPU_PKTLOG") != nullptr;
            static uint32_t last_logged = ~0u;
            if (pktlog && last_logged != wptr) { last_logged = wptr; Log("CP idle at wptr %u\n", wptr); }
            if (g_writeback) renderer::ForgetVertexUploads(), Store32(g_writeback, g_rptr);
            static uint64_t idle = 0;
            if (++idle % 20000 == 0) Log("CP idle: rptr=wptr=%u of %u dwords, writeback 0x%08x -> %u\n", g_rptr, g_ring_dwords, g_writeback, g_writeback ? Load32(g_writeback) : 0);
            std::this_thread::sleep_for(std::chrono::microseconds(100));
            continue;
        }
        static const bool fencelog = getenv("TOV_GPU_FENCELOG") != nullptr;
        if (fencelog) fprintf(stderr, "[gpu] CP kick rptr %u -> wptr %u\n", g_rptr, wptr);
        Stream s{g_ring, g_ring_dwords, true, g_rptr, wptr};
        g_cp_state = 1;
        g_last_kick_wptr = wptr;
        Remember('K', g_rptr, wptr);
        ExecuteStream(s);
        g_rptr = wptr;
        g_cp_state = 0;
        if (g_writeback) renderer::ForgetVertexUploads(), Store32(g_writeback, g_rptr);
        NotifyProgress();
    }
}

}  // namespace

void InitializeRingBuffer(uint32_t guest_base, uint32_t size_log2) {
    g_ring = guest_base;
    g_ring_dwords = (1u << (size_log2 + 3)) / 4;  // size_log2 counts qwords
    g_rptr = 0;
    Log("ring buffer at 0x%08x, %u dwords\n", g_ring, g_ring_dwords);
}

void EnableWriteBack(uint32_t guest_ptr) { g_writeback = guest_ptr; }

void SetInterruptCallback(uint32_t function, uint32_t user_data) {
    g_interrupt_fn = function;
    g_interrupt_user = user_data;
}

void Start() {
    if (g_started.exchange(true) || !g_ring) return;
    // Memory-mapped registers the title reads (values as Xenia reports them): EDRAM timing, bus control, display
    // vertical counter, interrupt status (always vblank) and the 1280x720 viewport size.
    const uint32_t window = kRegisterWindow;
    Store32(window + 4 * 0x0F00, 0x08100748);
    Store32(window + 4 * 0x0F01, 0x0000200E);
    Store32(window + 4 * 0x194C, 0x000002D0);
    Store32(window + 4 * 0x1951, 1);
    Store32(window + 4 * 0x1961, 0x050002D0);
    std::thread(Run).detach();
    // TOV_GPU_STALL_SECONDS=N (default 15, 0 disables): when no frame has been presented for N seconds, print what the command processor is
    // doing and the last fence it wrote, so a freeze can be told apart (guest waiting for a fence that was never submitted, or the CP stuck).
    const uint32_t stall_s = getenv("TOV_GPU_STALL_SECONDS") ? uint32_t(atoi(getenv("TOV_GPU_STALL_SECONDS"))) : 15;
    if (stall_s)
        std::thread([stall_s] {
            uint64_t last = g_swaps.load();
            uint32_t still = 0;
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
                const uint64_t now = g_swaps.load();
                if (now != last || now == 0) { last = now; still = 0; continue; }
                if (++still % stall_s) continue;
                const uint32_t wptr = Load32(kWptrRegister) % g_ring_dwords;
                fprintf(stderr, "[tov] no frame for %u s after swap %llu: CP %s, rptr %u wptr %u (last kick to %u), last fence 0x%08x <- 0x%08x, last IB 0x%08x, fence memory 0x%08x 0x%08x, %u dropped packets\n",
                        still, (unsigned long long)now, g_cp_state == 0 ? "idle" : g_cp_state == 1 ? "executing" : "in WAIT_REG_MEM", g_rptr, wptr, g_last_kick_wptr.load(),
                        g_last_fence_addr.load(), g_last_fence_value.load(), g_last_ib.load(), Load32(GpuAddr(0x0d022000)), Load32(GpuAddr(0x0d022004)), g_dropped_packets.load());
                if (still == stall_s) {
                    PrintBlockedWaits(2.0);
                    PrintJournal(96);
                    const uint32_t pos = g_history_pos.load();
                    for (uint32_t i = pos > 48 ? pos - 48 : 0; i < pos; ++i) {
                        const HistoryEntry& e = g_history[i % 256];
                        fprintf(stderr, "[tov]   %c 0x%08x 0x%08x 0x%08x\n", e.kind, e.a, e.b, e.c);
                    }
                }
            }
        }).detach();
}

uint64_t SwapCount() { return g_swaps.load(); }

}  // namespace tov::gpu
