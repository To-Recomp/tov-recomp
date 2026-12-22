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

struct FormatInfo {
    VkFormat vk;
    uint32_t bw, bh, bytes;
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

struct Geometry {
    FormatInfo fi;
    uint32_t width, height, depth;
    uint32_t wb, hb;           // size in blocks
    uint32_t pitch_blocks;     // storage pitch in blocks (aligned)
    uint32_t height_blocks_aligned;
    bool cube, volume, tiled;
};

bool Describe(const xenos::xe_gpu_texture_fetch_t& f, Geometry& g) {
    if (!Lookup(f.format, g.fi)) return false;
    g.cube = f.dimension == xenos::DataDimension::kCube;
    g.volume = f.dimension == xenos::DataDimension::k3D;
    if (f.dimension == xenos::DataDimension::k1D) {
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
    g.wb = (g.width + g.fi.bw - 1) / g.fi.bw;
    g.hb = (g.height + g.fi.bh - 1) / g.fi.bh;
    g.tiled = f.tiled;
    const uint32_t align = texture_address::kStoragePitchHeightAlignmentBlocks;
    g.pitch_blocks = std::max((uint32_t(f.pitch) * 32) / g.fi.bw, (g.wb + align - 1) / align * align);
    g.height_blocks_aligned = (g.hb + align - 1) / align * align;
    return true;
}

}  // namespace

uint32_t TextureGuestBytes(const xenos::xe_gpu_texture_fetch_t& f) {
    Geometry g;
    if (!Describe(f, g)) return 0;
    uint32_t slice = g.pitch_blocks * g.height_blocks_aligned * g.fi.bytes;
    return slice * (g.volume ? ((g.depth + 3) & ~3u) : g.depth);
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
    const uint32_t bpb_log2 = Log2(g.fi.bytes);
    const uint32_t slice_storage = g.pitch_blocks * g.height_blocks_aligned * g.fi.bytes;
    const uint32_t slice_out = g.wb * g.hb * g.fi.bytes;
    out.data.assign(size_t(slice_out) * g.depth, 0);
    const uint32_t base = GpuAddr(f.base_address << 12);
    const auto endian = f.endianness;
    // 3D textures are macro-tiled over their depth too; everything else is a stack of 2D slices.
    const bool tiled3d = g.volume && g.tiled;
    for (uint32_t z = 0; z < g.depth; ++z) {
        const uint8_t* src = Ptr<uint8_t>(base) + (tiled3d ? 0 : size_t(z) * slice_storage);
        uint8_t* dst = out.data.data() + size_t(z) * slice_out;
        for (uint32_t y = 0; y < g.hb; ++y) {
            for (uint32_t x = 0; x < g.wb; ++x) {
                const uint32_t off = tiled3d ? uint32_t(texture_address::Tiled3D(int32_t(x), int32_t(y), int32_t(z), g.pitch_blocks, g.height_blocks_aligned, bpb_log2))
                                     : g.tiled ? uint32_t(texture_address::Tiled2D(int32_t(x), int32_t(y), g.pitch_blocks, bpb_log2))
                                               : (y * g.pitch_blocks + x) * g.fi.bytes;
                uint8_t* d = dst + (size_t(y) * g.wb + x) * g.fi.bytes;
                memcpy(d, src + off, g.fi.bytes);
            }
        }
    }
    // Endian conversion on 32-bit words (texels of 1 and 2 bytes share words, which the swap modes account for).
    auto swap_words = [&](uint8_t* p, size_t n) {
        for (size_t i = 0; i + 4 <= n; i += 4) {
            uint32_t w;
            memcpy(&w, p + i, 4);
            w = xenos::GpuSwap(w, endian);
            memcpy(p + i, &w, 4);
        }
        // trailing bytes of 1/2-byte texel rows that do not fill a word
        if (n % 4 && (endian == xenos::Endian::k8in16 || endian == xenos::Endian::k8in32) && g.fi.bytes == 2) {
            std::swap(p[n - 2], p[n - 1]);
        }
    };
    swap_words(out.data.data(), out.data.size());
    return true;
}

}  // namespace tov::gpu
