// XMA audio hardware: the console decodes XMA streams in hardware. The guest fills 64-byte context blocks (input buffers of 2 KB
// packets, an output ring of 256-byte blocks) and kicks them through the register window at 0x7FEA0000; this module watches
// the registers, decodes the packets with libavcodec's xma2 decoder and writes 16-bit big-endian PCM into the output rings.
// Built only with TOV_FFMPEG (tools/build_ffmpeg.sh): without it contexts exist but stay silent. GPL v3, see ../../LICENSE.
#include "xma.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "guest.h"

#ifdef TOV_HAVE_FFMPEG
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>
}
#endif

namespace tov::xma {
namespace {

constexpr uint32_t kRegisterBase = 0x7FEA0000;
constexpr uint32_t kContextCount = 320, kContextSize = 64;
constexpr uint32_t kBytesPerPacket = 2048, kBitsPerPacket = kBytesPerPacket * 8;
// Register indices (word = (address & 0xFFFF) / 4), see Xenia's xma_register_table.inc.
constexpr uint32_t kRegContextArray = 0x600, kRegCurrentContext = 0x606, kRegKick = 0x650, kRegLock = 0x690, kRegClear = 0x6A0;

// The registers are little-endian on the bus; the guest swaps (lwbrx/stwbrx), so they are read and written raw.
uint32_t Reg(uint32_t index) { return *Ptr<uint32_t>(kRegisterBase + index * 4); }
void SetReg(uint32_t index, uint32_t v) { *Ptr<uint32_t>(kRegisterBase + index * 4) = v; }

// The 64-byte context block in guest order, as bit fields over 32-bit words (word 0 is the first big-endian dword).
struct Block {
    uint32_t w[16];
    static uint32_t Get(uint32_t word, int shift, int bits) { return (word >> shift) & ((1u << bits) - 1); }
    static void Put(uint32_t& word, int shift, int bits, uint32_t v) {
        const uint32_t mask = ((1u << bits) - 1) << shift;
        word = (word & ~mask) | ((v << shift) & mask);
    }
    // The fields count from the most significant bit of each big-endian dword, as the hardware documents them (Xenia's layout,
    // which fills bit fields from the least significant bit of the dword read in host order after a byte swap).
    uint32_t input0_packets() const { return Get(w[0], 0, 12); }
    uint32_t loop_count() const { return Get(w[0], 12, 8); }
    bool input0_valid() const { return Get(w[0], 20, 1); }
    bool input1_valid() const { return Get(w[0], 21, 1); }
    uint32_t out_blocks() const { return Get(w[0], 22, 5); }
    uint32_t out_write() const { return Get(w[0], 27, 5); }
    void set_input0_valid(bool v) { Put(w[0], 20, 1, v); }
    void set_input1_valid(bool v) { Put(w[0], 21, 1, v); }
    void set_out_write(uint32_t v) { Put(w[0], 27, 5, v); }
    uint32_t input1_packets() const { return Get(w[1], 0, 12); }
    uint32_t sample_rate() const { return Get(w[1], 27, 2); }
    bool stereo() const { return Get(w[1], 29, 1); }
    bool out_valid() const { return Get(w[1], 31, 1); }
    void set_out_valid(bool v) { Put(w[1], 31, 1, v); }
    uint32_t read_offset() const { return Get(w[2], 0, 26); }
    void set_read_offset(uint32_t v) { Put(w[2], 0, 26, v); }
    uint32_t loop_start() const { return Get(w[3], 0, 26); }
    uint32_t loop_end() const { return Get(w[4], 0, 26); }
    uint32_t current_buffer() const { return Get(w[4], 31, 1); }
    void set_current_buffer(uint32_t v) { Put(w[4], 31, 1, v); }
    void set_loop_count(uint32_t v) { Put(w[0], 12, 8, v); }
    uint32_t in0_ptr() const { return w[5]; }
    uint32_t in1_ptr() const { return w[6]; }
    uint32_t out_ptr() const { return w[7]; }
    uint32_t out_read() const { return Get(w[9], 0, 5); }
};

struct Context {
    bool allocated = false, enabled = false, flushed = false;
    std::mutex lock;
    uint32_t last_offset = ~0u;  // the read offset we left; another value means the guest restarted the stream
    uint32_t channels = 0, rate = 0;
    std::vector<uint8_t> pcm;    // decoded 16-bit big-endian samples not yet in the output ring
#ifdef TOV_HAVE_FFMPEG
    AVCodecContext* codec = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* packet = nullptr;
#endif
};

Context g_contexts[kContextCount];
uint32_t g_array = 0;
std::mutex g_alloc_mutex;
std::once_flag g_started;

uint32_t ContextAddress(uint32_t i) { return g_array + i * kContextSize; }

Block Load(uint32_t addr) {
    Block b;
    for (int i = 0; i < 16; ++i) b.w[i] = Load32(addr + 4 * i);
    return b;
}
// Only the words a decode pass changes are written back, so the guest's concurrent edits of the others survive.
void StoreWords(uint32_t addr, const Block& b, uint32_t mask) {
    for (int i = 0; i < 16; ++i)
        if (mask & (1u << i)) Store32(addr + 4 * i, b.w[i]);
}

#ifdef TOV_HAVE_FFMPEG
void CloseCodec(Context& c) {
    if (c.codec) avcodec_free_context(&c.codec);
    if (c.frame) av_frame_free(&c.frame);
    if (c.packet) av_packet_free(&c.packet);
    c.channels = c.rate = 0;
}

bool OpenCodec(Context& c, uint32_t channels, uint32_t rate) {
    CloseCodec(c);
    const AVCodec* codec = avcodec_find_decoder_by_name("xma2");
    if (!codec) return false;
    c.codec = avcodec_alloc_context3(codec);
    c.frame = av_frame_alloc();
    c.packet = av_packet_alloc();
    if (!c.codec || !c.frame || !c.packet) return false;
    c.codec->sample_rate = int(rate);
    av_channel_layout_default(&c.codec->ch_layout, int(channels));
    // XMA2WAVEFORMATEX: one stream, channel mask (front left/right, or front centre).
    c.codec->extradata = static_cast<uint8_t*>(av_mallocz(34 + AV_INPUT_BUFFER_PADDING_SIZE));
    c.codec->extradata_size = 34;
    c.codec->extradata[0] = 1;
    const uint32_t mask = channels == 2 ? 3 : 4;
    memcpy(c.codec->extradata + 2, &mask, 4);
    if (avcodec_open2(c.codec, codec, nullptr) < 0) { CloseCodec(c); return false; }
    c.channels = channels;
    c.rate = rate;
    return true;
}

// Feeds one 2 KB packet (our stream only: the skip count is cleared) and appends the decoded samples to c.pcm.
void DecodePacket(Context& c, const uint8_t* guest_packet) {
    uint8_t buf[kBytesPerPacket + AV_INPUT_BUFFER_PADDING_SIZE] = {};
    memcpy(buf, guest_packet, kBytesPerPacket);
    buf[3] = 0;  // header bits 24..31: packets of other streams to skip
    c.packet->data = buf;
    c.packet->size = kBytesPerPacket;
    if (avcodec_send_packet(c.codec, c.packet) < 0) return;
    while (avcodec_receive_frame(c.codec, c.frame) == 0) {
        const int n = c.frame->nb_samples;
        const size_t at = c.pcm.size();
        c.pcm.resize(at + size_t(n) * c.channels * 2);
        for (int i = 0; i < n; ++i)
            for (uint32_t ch = 0; ch < c.channels; ++ch) {
                float f = reinterpret_cast<const float*>(c.frame->extended_data[ch])[i];
                f = std::clamp(f, -1.0f, 1.0f);
                const int16_t s = int16_t(std::lrintf(f * 32767.0f));
                uint8_t* out = &c.pcm[at + (size_t(i) * c.channels + ch) * 2];
                out[0] = uint8_t(uint16_t(s) >> 8);  // big endian
                out[1] = uint8_t(uint16_t(s) & 0xFF);
            }
        av_frame_unref(c.frame);
    }
}

// End of stream: drains what the decoder still holds into c.pcm and prepares it for a new stream.
void FlushCodec(Context& c) {
    if (!c.codec) return;
    avcodec_send_packet(c.codec, nullptr);
    while (avcodec_receive_frame(c.codec, c.frame) == 0) {
        const int n = c.frame->nb_samples;
        const size_t at = c.pcm.size();
        c.pcm.resize(at + size_t(n) * c.channels * 2);
        for (int i = 0; i < n; ++i)
            for (uint32_t ch = 0; ch < c.channels; ++ch) {
                const float f = std::clamp(reinterpret_cast<const float*>(c.frame->extended_data[ch])[i], -1.0f, 1.0f);
                const int16_t v = int16_t(std::lrintf(f * 32767.0f));
                uint8_t* out = &c.pcm[at + (size_t(i) * c.channels + ch) * 2];
                out[0] = uint8_t(uint16_t(v) >> 8);
                out[1] = uint8_t(uint16_t(v) & 0xFF);
            }
        av_frame_unref(c.frame);
    }
    avcodec_flush_buffers(c.codec);
}
#endif

uint32_t Phys(uint32_t physical) { return 0xA0000000u | (physical & 0x1FFFFFFFu); }  // the physical-memory view of the guest space

// One pass over an enabled context: decode packets while the output ring has room and input remains.
void Work(uint32_t index) {
    Context& c = g_contexts[index];
    std::lock_guard lock(c.lock);
    if (!c.allocated || !c.enabled) return;
    c.enabled = false;
    const uint32_t addr = ContextAddress(index);
    Block b = Load(addr);
    static int logged = 0;
    if (logged++ < 40) { Log("XMA work ctx %u:", index); for (int i = 0; i < 16; ++i) Log(" %08x", b.w[i]); Log("\n"); }
    uint32_t changed = 0;  // words of the block to write back
    if (!b.out_valid()) return;
    if (!b.input0_valid() && !b.input1_valid() && c.pcm.size() < 256 && (c.flushed || !c.codec)) {
        b.set_out_valid(false);
        StoreWords(addr, b, 1u << 1);
        return;
    }
#ifdef TOV_HAVE_FFMPEG
    const uint32_t channels = b.stereo() ? 2 : 1;
    static const uint32_t kRates[4] = {24000, 32000, 44100, 48000};
    // The decoder keeps its state across input buffers (a frame spans packets); it restarts for a new stream: first use, another
    // format, or after the previous stream ran dry (see below).
    if (!c.codec || c.channels != channels || c.rate != kRates[b.sample_rate()]) {
        static int reopen = 0;
        if (reopen++ < 60) Log("XMA ctx %u (re)open: codec %d ch %u/%u rate %u offset %u last %u\n", index, int(c.codec != nullptr), c.channels, channels, kRates[b.sample_rate()], b.read_offset(), c.last_offset);
        if (!OpenCodec(c, channels, kRates[b.sample_rate()])) return;
        c.pcm.clear();
        c.flushed = false;
    }
    if (const char* dump = getenv("TOV_XMA_DUMP")) {  // TOV_XMA_DUMP=<dir>: the input buffers each context is given, for offline analysis
        static std::mutex m;
        static std::vector<uint32_t> seen;
        std::lock_guard dl(m);
        for (int k = 0; k < 2; ++k) {
            if (!(k ? b.input1_valid() : b.input0_valid())) continue;
            const uint32_t ptr = k ? b.in1_ptr() : b.in0_ptr();
            const uint32_t key = ptr ^ (index << 28);
            if (std::find(seen.begin(), seen.end(), key) != seen.end() || seen.size() > 60) continue;
            seen.push_back(key);
            char path[512];
            snprintf(path, sizeof(path), "%s/ctx%u_%08x_%uch_%uhz.xma", dump, index, ptr, b.stereo() ? 2 : 1, kRates[b.sample_rate()]);
            if (FILE* f = fopen(path, "wb")) { fwrite(Ptr<uint8_t>(Phys(ptr)), kBytesPerPacket, k ? b.input1_packets() : b.input0_packets(), f); fclose(f); }
        }
    }
    uint8_t* const ring = Ptr<uint8_t>(Phys(b.out_ptr()));
    const uint32_t blocks = b.out_blocks(), read = b.out_read();
    uint32_t write = b.out_write();
    bool wrote = false;
    auto set_offset = [&](uint32_t bits) { b.set_read_offset(bits); c.last_offset = bits; changed |= 1u << 2; };
    for (int guard = 0; blocks && guard < 256; ++guard) {
        // Decoded audio goes to the ring in 256-byte blocks; the ring is full when the write block meets the read block.
        const uint32_t free_blocks = write == read && !wrote ? blocks : (read + blocks - write) % blocks;
        const uint32_t take = std::min<uint32_t>(uint32_t(c.pcm.size() / 256), free_blocks);
        static FILE* pcm_dump = getenv("TOV_XMA_PCM") ? fopen(getenv("TOV_XMA_PCM"), "wb") : nullptr;  // context 0's PCM in ring order
        if (pcm_dump && index == 0) fwrite(c.pcm.data(), 256, take, pcm_dump);
        for (uint32_t k = 0; k < take; ++k) {
            memcpy(ring + write * 256, c.pcm.data() + k * 256, 256);
            write = (write + 1) % blocks;
        }
        c.pcm.erase(c.pcm.begin(), c.pcm.begin() + take * 256);
        wrote = wrote || take;
        if (take == free_blocks && free_blocks) { if (c.pcm.size() >= 256) break; }
        if (wrote && write == read) break;  // full
        if (c.pcm.size() >= 256) continue;
        // More audio is needed: the next packet of the current input buffer.
        uint32_t cur = b.current_buffer();
        if (!(cur ? b.input1_valid() : b.input0_valid())) {
            if (!(cur ? b.input0_valid() : b.input1_valid())) {  // out of data: the decoder holds back about 4096 samples, flush them
                if (!c.flushed) { FlushCodec(c); c.flushed = true; continue; }
                break;
            }
            cur ^= 1;
            b.set_current_buffer(cur);
            changed |= 1u << 4;
            set_offset(0);
        }
        const uint32_t packets = cur ? b.input1_packets() : b.input0_packets();
        uint32_t packet = b.read_offset() / kBitsPerPacket;
        // Loop: when the read position passes the loop end the stream continues at the loop start (packet precision).
        if (b.loop_count() > 0 && b.loop_start() < b.loop_end() && b.read_offset() >= b.loop_end()) {
            set_offset(b.loop_start());
            if (b.loop_count() < 255) b.set_loop_count(b.loop_count() - 1);
            changed |= 1u << 0;
            avcodec_flush_buffers(c.codec);
            continue;
        }
        if (packet >= packets) {  // buffer used up: the guest refills it while the other one plays
            if (cur) b.set_input1_valid(false); else b.set_input0_valid(false);
            changed |= 1u << 0;
            b.set_current_buffer(cur ^ 1);
            changed |= 1u << 4;
            set_offset(0);
            continue;
        }
        c.flushed = false;
        const uint8_t* p = Ptr<uint8_t>(Phys(cur ? b.in1_ptr() : b.in0_ptr()) + packet * kBytesPerPacket);
        const uint32_t skip = p[3];
        DecodePacket(c, p);
        set_offset((packet + 1 + skip) * kBitsPerPacket + 32);
    }
    b.set_out_write(write);
    changed |= 1u << 0;
    if (wrote && blocks && write == read) { b.set_out_valid(false); changed |= 1u << 1; }
    StoreWords(addr, b, changed);
#endif
}

void WorkerMain() {
    uint32_t rotate = 1;
    for (;;) {
        bool busy = false;
        SetReg(kRegCurrentContext, rotate = (rotate + 1) % kContextCount);  // XMABlockWhileInUse spins until its context is not current
        for (uint32_t k = 0; k < 10; ++k) {
            const uint32_t kick = Reg(kRegKick + k), lock = Reg(kRegLock + k), clear = Reg(kRegClear + k);
            if (kick) { SetReg(kRegKick + k, 0); Log("XMA kick group %u mask %08x\n", k, kick); }
            if (lock) SetReg(kRegLock + k, 0);
            if (clear) SetReg(kRegClear + k, 0);
            for (uint32_t i = 0; i < 32; ++i) {
                Context& c = g_contexts[k * 32 + i];
                if (clear >> i & 1) {
                    std::lock_guard lk(c.lock);
                    Block b = Load(ContextAddress(k * 32 + i));
                    b.set_input0_valid(false);
                    b.set_input1_valid(false);
                    b.set_out_valid(false);
                    b.set_out_write(0);
                    uint32_t cleared = b.w[9];
                    cleared &= ~31u;
                    b.w[9] = cleared;
                    StoreWords(ContextAddress(k * 32 + i), b, 1u | 2u | 512u);
                    c.pcm.clear();
                    c.last_offset = ~0u;
                }
                if (lock >> i & 1) { std::lock_guard lk(c.lock); c.enabled = false; }
                if (kick >> i & 1) { std::lock_guard lk(c.lock); c.enabled = true; }
            }
        }
        for (uint32_t i = 0; i < kContextCount; ++i)
            if (g_contexts[i].allocated && g_contexts[i].enabled) { Work(i); busy = true; }
        std::this_thread::sleep_for(busy ? std::chrono::microseconds(300) : std::chrono::milliseconds(1));
    }
}

void Start() {
    g_array = AllocVirtual(kContextCount * kContextSize, 0x100);
    SetReg(kRegContextArray, g_array & 0x1FFFFFFF);  // the array's physical address
    SetReg(kRegCurrentContext, 0);
    std::thread(WorkerMain).detach();
}

}  // namespace

void Init() {
#ifdef TOV_HAVE_FFMPEG
    av_log_set_level(AV_LOG_ERROR);  // the xma2 decoder warns about skipped-sample timestamps on every stream
#endif
    std::call_once(g_started, Start);
}

uint32_t AllocateContext() {
    Init();
    std::lock_guard lock(g_alloc_mutex);
    for (uint32_t i = 0; i < kContextCount; ++i)
        if (!g_contexts[i].allocated) {
            Context& c = g_contexts[i];
            std::lock_guard lk(c.lock);
            c.allocated = true;
            c.enabled = false;
            c.last_offset = ~0u;
            c.pcm.clear();
            memset(Ptr<uint8_t>(ContextAddress(i)), 0, kContextSize);
            return ContextAddress(i);
        }
    return 0;
}

void ReleaseContext(uint32_t guest_context) {
    if (!g_array || guest_context < g_array || guest_context >= g_array + kContextCount * kContextSize) return;
    const uint32_t i = (guest_context - g_array) / kContextSize;
    Context& c = g_contexts[i];
    std::lock_guard lock(c.lock);
    c.allocated = false;
    c.enabled = false;
#ifdef TOV_HAVE_FFMPEG
    CloseCodec(c);
#endif
    memset(Ptr<uint8_t>(ContextAddress(i)), 0, kContextSize);
}

}  // namespace tov::xma
