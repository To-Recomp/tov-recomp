// Host renderer interface (Vulkan). Called from the command-processor thread only. GPL v3, see ../../LICENSE.
#pragma once
#include <cstdint>

#include "gpu_shader.h"

namespace tov::gpu::renderer {

struct IndexBuffer {
    uint32_t guest_base;  // physical address
    uint32_t length;      // bytes available
    uint32_t count;       // indices to draw
    bool is_32bit;
    uint32_t endian;      // xenos::Endian
};

// Draws with the current register state. `index` is null for auto-indexed draws.
void Draw(const TranslatedShader* vs, const TranslatedShader* ps, uint32_t prim_type, uint32_t num_indices, const IndexBuffer* index);
// A resolve (EDRAM copy) was requested by a rectangle-list draw in copy mode.
void Resolve();
// The game presented a frame: front buffer description from the swap packet, and the fetch constant it describes.
void Swap(uint32_t front_phys, uint32_t width, uint32_t height);
// Vertex data is uploaded once per frame and reused by later draws of the same range (predicated tiling replays every
// draw). A title that rewrites vertices has to ask the GPU to flush its vertex cache over those bytes before drawing with
// them (COHER_STATUS_HOST); the command processor passes that request on here.
void InvalidateVertexUploads(uint32_t address, uint32_t bytes);
// Number of frames presented so far.
uint64_t FrameCounter();

}  // namespace tov::gpu::renderer
