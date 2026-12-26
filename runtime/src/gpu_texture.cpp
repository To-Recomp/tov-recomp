// Guest texture decoding (see gpu_texture.h). Tiling follows Xenia's texture_address.h (BSD 3-clause). GPL v3.
#include "gpu_texture.h"

#include <algorithm>
#include <cstring>

#include "guest.h"
#include "gpu_state.h"
#include "xenia/gpu/texture_address.h"

namespace tov::gpu {
namespace {

using namespace xe::gpu;
using xenos::TextureFormat;

// Formats the host has no equivalent for are expanded on the CPU to 8-bit single-channel images (see ExpandBlocks).
enum class Expand { kNone, kDxt3a, kDxt5a };

struct FormatInfo {
    VkFormat vk;
    uint32_t bw, bh, bytes;
    Expand expand = Expand::kNone;
};

bool Lookup(TextureFormat f, FormatInfo& i) {
    switch (f) {
        case TextureFormat::k_8: i = {VK_FORMAT_R8_UNORM, 1, 1, 1}; return true;
        case TextureFormat::k_1_5_5_5: i = {VK_FORMAT_A1R5G5B5_UNORM_PACK16, 1, 1, 2}; return true;
        case TextureFormat::k_5_6_5: i = {VK_FORMAT_R5G6B5_UNORM_PACK16, 1, 1, 2}; return true;
        case TextureFormat::k_8_8_8_8:
        case TextureFormat::k_8_8_8_8_A: i = {VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 4}; return true;
        case TextureFormat::k_2_10_10_10: i = {VK_FORMAT_A2B10G10R10_UNORM_PACK32, 1, 1, 4}; return true;
        case TextureFormat::k_8_8: i = {VK_FORMAT_R8G8_UNORM, 1, 1, 2}; return true;
        case TextureFormat::k_4_4_4_4: i = {VK_FORMAT_R4G4B4A4_UNORM_PACK16, 1, 1, 2}; return true;
        case TextureFormat::k_DXT1: i = {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, 4, 4, 8}; return true;
        case TextureFormat::k_DXT2_3: i = {VK_FORMAT_BC2_UNORM_BLOCK, 4, 4, 16}; return true;
        case TextureFormat::k_DXT4_5: i = {VK_FORMAT_BC3_UNORM_BLOCK, 4, 4, 16}; return true;
        case TextureFormat::k_DXN: i = {VK_FORMAT_BC5_UNORM_BLOCK, 4, 4, 16}; return true;
        // DXT3A: the 4-bit alpha half of a DXT2/3 block; DXT5A: the 8-bit alpha half of a DXT4/5 block (the BC4 layout). Both give one channel.
        case TextureFormat::k_DXT3A: i = {VK_FORMAT_R8_UNORM, 4, 4, 8, Expand::kDxt3a}; return true;
        case TextureFormat::k_DXT5A: i = {VK_FORMAT_R8_UNORM, 4, 4, 8, Expand::kDxt5a}; return true;
        case TextureFormat::k_16: i = {VK_FORMAT_R16_UNORM, 1, 1, 2}; return true;
        case TextureFormat::k_16_16: i = {VK_FORMAT_R16G16_UNORM, 1, 1, 4}; return true;
        case TextureFormat::k_16_16_16_16: i = {VK_FORMAT_R16G16B16A16_UNORM, 1, 1, 8}; return true;
        case TextureFormat::k_16_FLOAT: i = {VK_FORMAT_R16_SFLOAT, 1, 1, 2}; return true;
        case TextureFormat::k_16_16_FLOAT: i = {VK_FORMAT_R16G16_SFLOAT, 1, 1, 4}; return true;
        case TextureFormat::k_16_16_16_16_FLOAT: i = {VK_FORMAT_R16G16B16A16_SFLOAT, 1, 1, 8}; return true;
        case TextureFormat::k_32_FLOAT: i = {VK_FORMAT_R32_SFLOAT, 1, 1, 4}; return true;
        case TextureFormat::k_32_32_FLOAT: i = {VK_FORMAT_R32G32_SFLOAT, 1, 1, 8}; return true;
        case TextureFormat::k_32_32_32_32_FLOAT: i = {VK_FORMAT_R32G32B32A32_SFLOAT, 1, 1, 16}; return true;
        default: return false;
    }
}

uint32_t Log2(uint32_t v) { return uint32_t(__builtin_ctz(v)); }

// Where one mip level lies in guest memory. Layout follows Xenia's texture_util.cc (BSD 3-clause): levels from 1 on are stored
// one after another at mip_address with power-of-two sizes; once the shorter side is 16 texels or less, the remaining levels
// share one 32x32-block tail at fixed offsets.
struct Level {
    uint32_t width, height;    // texels
    uint32_t wb, hb;           // size in blocks
    bool in_mips;              // relative to mip_address, else to base_address
    uint32_t offset;           // bytes from that address to the level's first slice
    uint32_t pitch_blocks;     // storage pitch in blocks
    uint32_t rows;             // storage height in block rows
    uint32_t slice_stride;     // bytes between array slices
    uint32_t x, y;             // position inside the storage, in blocks (packed tail)
};

struct Geometry {
    FormatInfo fi;
    uint32_t width, height, depth;
    bool cube, volume, tiled;
    std::vector<Level> levels;
    TextureExtent extent;
};

uint32_t Align(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }
uint32_t Log2Ceil(uint32_t v) { return v <= 1 ? 0 : 32u - uint32_t(__builtin_clz(v - 1)); }

// Block offset of a level inside the packed tail (2D; Xenia's GetPackedMipOffset). False when the level is not packed.
bool PackedOffset(uint32_t width, uint32_t height, uint32_t level, const FormatInfo& fi, uint32_t& x, uint32_t& y) {
    x = y = 0;
    const uint32_t lw = Log2Ceil(width), lh = Log2Ceil(height), size = std::min(lw, lh);
    if (size > 4 + level) return false;
    const uint32_t first = size > 4 ? size - 4 : 0, n = level - first;
    if (n < 3)
        (lw > lh ? y : x) = 16u >> n;
    else
        (lw > lh ? x : y) = (1u << ((lw > lh ? lw : lh) - first)) >> (n - 2);
    x /= fi.bw;
    y /= fi.bh;
    return true;
}

bool Describe(const xenos::xe_gpu_texture_fetch_t& f, Geometry& g) {
    if (!Lookup(f.format, g.fi)) return false;
    g.cube = f.dimension == xenos::DataDimension::kCube;
    g.volume = f.dimension == xenos::DataDimension::k3D;
    const bool is_1d = f.dimension == xenos::DataDimension::k1D;
    if (is_1d) {
        g.width = f.size_1d.width + 1;
        g.height = 1;
        g.depth = 1;
    } else if (g.volume) {
        g.width = f.size_3d.width + 1;
        g.height = f.size_3d.height + 1;
        g.depth = f.size_3d.depth + 1;
    } else {
        g.width = f.size_2d.width + 1;
        g.height = f.size_2d.height + 1;
        g.depth = g.cube ? 6 : 1;
    }
    g.tiled = f.tiled;
    // Mips of volumes are not decoded (the game's only volume is the colour-grading table, without mips).
    uint32_t max_level = 0;
    if (!is_1d && !g.volume && f.mip_address && f.base_address)
        max_level = std::min<uint32_t>(f.mip_max_level, 31u - uint32_t(__builtin_clz(std::max(g.width, g.height))));
    const bool packed = !is_1d && !g.volume && f.packed_mips;
    const uint32_t lw = Log2Ceil(g.width), lh = Log2Ceil(g.height);
    const uint32_t packed_level = packed ? (std::min(lw, lh) > 4 ? std::min(lw, lh) - 4 : 0) : UINT32_MAX;
    const uint32_t align = texture_address::kStoragePitchHeightAlignmentBlocks;
    g.levels.clear();
    g.extent = {};
    uint32_t mip_offset = 0;
    Level stored{};  // storage of the latest level with its own place; packed levels after it share it
    for (uint32_t l = 0; l <= max_level; ++l) {
        Level v{};
        v.width = std::max(g.width >> l, 1u);
        v.height = std::max(g.height >> l, 1u);
        v.wb = (v.width + g.fi.bw - 1) / g.fi.bw;
        v.hb = (v.height + g.fi.bh - 1) / g.fi.bh;
        // A new storage block: the base, or a mip up to the packed level. A packed base (level 0) does not hold the mips:
        // their tail is stored again at mip_address.
        if (l == 0 || l <= packed_level || (packed_level == 0 && l == 1)) {
            const uint32_t store = packed_level == 0 ? 0 : l;  // the size that fixes the storage dimensions
            v.in_mips = l != 0;
            uint32_t pitch_texels, rows_texels;
            if (l == 0) {
                pitch_texels = std::max(uint32_t(f.pitch) * 32, g.width);
                rows_texels = g.height;
            } else {
                pitch_texels = std::max((1u << lw) >> store, 1u);
                rows_texels = std::max((1u << lh) >> store, 1u);
            }
            v.pitch_blocks = Align((pitch_texels + g.fi.bw - 1) / g.fi.bw, align);
            if (!g.tiled && l != 0) v.pitch_blocks = Align(v.pitch_blocks * g.fi.bytes, 256) / g.fi.bytes;
            v.rows = Align((rows_texels + g.fi.bh - 1) / g.fi.bh, align);
            v.slice_stride = Align(v.pitch_blocks * v.rows * g.fi.bytes * (g.volume ? Align(g.depth, 4) : 1u), 4096);
            v.offset = v.in_mips ? mip_offset : 0;
            if (v.in_mips) mip_offset += v.slice_stride * g.depth;
            stored = v;
        } else {
            v.in_mips = stored.in_mips;
            v.offset = stored.offset;
            v.pitch_blocks = stored.pitch_blocks;
            v.rows = stored.rows;
            v.slice_stride = stored.slice_stride;
        }
        if (packed) PackedOffset(g.width, g.height, l, g.fi, v.x, v.y);
        uint32_t& end = v.in_mips ? g.extent.mips : g.extent.base;
        end = std::max(end, v.offset + v.slice_stride * (g.volume ? 1u : g.depth));
        g.levels.push_back(v);
    }
    return true;
}

// Replaces the 4x4 blocks of an untiled, endian-converted slice stack by plain 8-bit texels.
std::vector<uint8_t> ExpandBlocks(Expand kind, const std::vector<uint8_t>& blocks, uint32_t width, uint32_t height, uint32_t depth, uint32_t wb, uint32_t hb) {
    std::vector<uint8_t> out(size_t(width) * height * depth);
    for (uint32_t z = 0; z < depth; ++z)
        for (uint32_t by = 0; by < hb; ++by)
            for (uint32_t bx = 0; bx < wb; ++bx) {
                const uint8_t* b = blocks.data() + ((size_t(z) * hb + by) * wb + bx) * 8;
                uint8_t texel[16];
                if (kind == Expand::kDxt3a) {
                    // Sixteen 4-bit values, row by row, the first texel of a row in the low nibble.
                    for (int i = 0; i < 16; ++i) texel[i] = uint8_t(((b[i >> 1] >> ((i & 1) * 4)) & 0xF) * 17);
                } else {
                    // Two 8-bit endpoints and sixteen 3-bit indices (the alpha block of DXT5 / BC4).
                    const unsigned a0 = b[0], a1 = b[1];
                    unsigned pal[8] = {a0, a1};
                    if (a0 > a1) {
                        for (unsigned k = 1; k <= 6; ++k) pal[1 + k] = ((7 - k) * a0 + k * a1) / 7;
                    } else {
                        for (unsigned k = 1; k <= 4; ++k) pal[1 + k] = ((5 - k) * a0 + k * a1) / 5;
                        pal[6] = 0;
                        pal[7] = 255;
                    }
                    uint64_t bits = 0;
                    for (int i = 0; i < 6; ++i) bits |= uint64_t(b[2 + i]) << (8 * i);
                    for (int i = 0; i < 16; ++i) texel[i] = uint8_t(pal[(bits >> (3 * i)) & 7]);
                }
                for (uint32_t j = 0; j < 4; ++j)
                    for (uint32_t i = 0; i < 4; ++i) {
                        const uint32_t x = bx * 4 + i, y = by * 4 + j;
                        if (x < width && y < height) out[(size_t(z) * height + y) * width + x] = texel[j * 4 + i];
                    }
            }
    return out;
}

}  // namespace

TextureExtent TextureGuestBytes(const xenos::xe_gpu_texture_fetch_t& f) {
    Geometry g;
    if (!Describe(f, g)) return {};
    return g.extent;
}

bool DecodeTexture(const xenos::xe_gpu_texture_fetch_t& f, DecodedTexture& out) {
    Geometry g;
    if (!Describe(f, g)) return false;
    // Cube maps store their six faces back to back, 3D textures as macro-tiled volumes; both are decoded as 2D slices
    // here (tiled volumes use the 3D macro-tiling).
    out.format = g.fi.vk;
    out.width = g.width;
    out.height = g.height;
    out.depth = g.depth;
    out.block_width = g.fi.bw;
    out.block_height = g.fi.bh;
    out.bytes_per_block = g.fi.bytes;
    out.cube = g.cube;
    out.volume = g.volume;
    out.replicate_r = g.fi.expand != Expand::kNone;
    out.data.clear();
    out.level_offsets.clear();
    const uint32_t bpb_log2 = Log2(g.fi.bytes);
    // Byte i of guest data holds byte i ^ swap of the host data (8-in-16, 8-in-32, 16-in-32).
    const auto endian = f.endianness;
    const uint32_t swap = endian == xenos::Endian::k8in16 ? 1 : endian == xenos::Endian::k8in32 ? 3 : endian == xenos::Endian::k16in32 ? 2 : 0;
    // 3D textures are macro-tiled over their depth too; everything else is a stack of 2D slices.
    const bool tiled3d = g.volume && g.tiled;
    std::vector<uint8_t> blocks;
    for (const Level& v : g.levels) {
        const uint8_t* level_src = Ptr<uint8_t>(GpuAddr(uint32_t(v.in_mips ? f.mip_address : f.base_address) << 12)) + v.offset;
        const size_t slice_out = size_t(v.wb) * v.hb * g.fi.bytes;
        blocks.assign(slice_out * g.depth, 0);
        for (uint32_t z = 0; z < g.depth; ++z) {
            const uint8_t* src = level_src + (tiled3d ? 0 : size_t(z) * (g.volume ? v.pitch_blocks * v.rows * g.fi.bytes : v.slice_stride));
            uint8_t* dst = blocks.data() + size_t(z) * slice_out;
            for (uint32_t y = 0; y < v.hb; ++y) {
                for (uint32_t x = 0; x < v.wb; ++x) {
                    const uint32_t sx = v.x + x, sy = v.y + y;
                    const uint32_t off = tiled3d ? uint32_t(texture_address::Tiled3D(int32_t(sx), int32_t(sy), int32_t(z), v.pitch_blocks, v.rows, bpb_log2))
                                         : g.tiled ? uint32_t(texture_address::Tiled2D(int32_t(sx), int32_t(sy), v.pitch_blocks, bpb_log2))
                                                   : (sy * v.pitch_blocks + sx) * g.fi.bytes;
                    uint8_t* d = dst + (size_t(y) * v.wb + x) * g.fi.bytes;
                    if (swap)
                        for (uint32_t i = 0; i < g.fi.bytes; ++i) d[i] = src[(off + i) ^ swap];
                    else
                        memcpy(d, src + off, g.fi.bytes);
                }
            }
        }
        out.level_offsets.push_back(out.data.size());
        if (g.fi.expand != Expand::kNone) {
            const std::vector<uint8_t> texels = ExpandBlocks(g.fi.expand, blocks, v.width, v.height, g.depth, v.wb, v.hb);
            out.data.insert(out.data.end(), texels.begin(), texels.end());
        } else {
            out.data.insert(out.data.end(), blocks.begin(), blocks.end());
        }
        // Vulkan wants each level's copy offset aligned to the texel block size and to 4.
        out.data.resize((out.data.size() + 15) & ~size_t(15));
    }
    if (g.fi.expand != Expand::kNone) {
        out.block_width = out.block_height = 1;
        out.bytes_per_block = 1;
    }
    return true;
}

}  // namespace tov::gpu
