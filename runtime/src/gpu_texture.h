// Guest texture decoding: untiling, endian conversion and the mapping of Xenos texture formats to Vulkan formats.
// GPL v3, see ../../LICENSE.
#pragma once
#include <cstdint>
#include <vector>

#include <vulkan/vulkan.h>

#include "xenia/gpu/xenos.h"

namespace tov::gpu {

struct DecodedTexture {
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0, height = 0, depth = 1;  // texels; depth is the slice count (3D) or face count (cube)
    uint32_t block_width = 1, block_height = 1, bytes_per_block = 4;
    bool cube = false, volume = false;
    bool replicate_r = false;   // single-channel texture that the guest reads as (r, r, r, r)
    std::vector<uint8_t> data;  // linear blocks, rows tightly packed, levels after one another, slices after one another in a level
    std::vector<size_t> level_offsets;  // start of each mip level in `data`; level L is max(width >> L, 1) x max(height >> L, 1)
};

// Reads the texture a fetch constant describes from guest memory: the base level and, for 2D and cube textures, the mip levels
// up to the fetch constant's mip_max_level (packed mip tail included). Returns false for formats not supported yet (the
// caller substitutes a placeholder).
bool DecodeTexture(const xe::gpu::xenos::xe_gpu_texture_fetch_t& fetch, DecodedTexture& out);

// The guest memory DecodeTexture reads at most, for cache validation hashing: the base level at base_address and, when the
// texture has mips, `mips` bytes at mip_address. Zero `base` means the format is not supported.
struct TextureExtent {
    uint32_t base = 0, mips = 0;
};
TextureExtent TextureGuestBytes(const xe::gpu::xenos::xe_gpu_texture_fetch_t& fetch);

}  // namespace tov::gpu
