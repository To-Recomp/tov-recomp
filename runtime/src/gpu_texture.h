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
    std::vector<uint8_t> data;  // linear blocks, rows tightly packed, slices after one another
};

// Reads the base mip level of the texture a fetch constant describes from guest memory. Returns false for formats not
// supported yet (the caller substitutes a placeholder).
bool DecodeTexture(const xe::gpu::xenos::xe_gpu_texture_fetch_t& fetch, DecodedTexture& out);

// Number of bytes DecodeTexture reads from guest memory at most (for cache validation hashing).
uint32_t TextureGuestBytes(const xe::gpu::xenos::xe_gpu_texture_fetch_t& fetch);

}  // namespace tov::gpu
