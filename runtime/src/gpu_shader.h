// Xenos shader microcode to GLSL. The parsing layer is Xenia's (third_party/xenia); this file is the GLSL back end.
// GPL v3, see ../../LICENSE.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "xenia/gpu/shader.h"
#include "xenia/gpu/shader_translator.h"

namespace tov::gpu {

// Binding layout shared by the generated GLSL and the renderer.
constexpr uint32_t kFloatConstantsPerStage = 256;
constexpr uint32_t kVertexFetchConstants = 96;
constexpr uint32_t kTextureFetchConstants = 32;
// Combined image sampler bindings in descriptor set 1: 2D at fetch constant, 3D at 32 + fetch constant, cube at 64 + ...
constexpr uint32_t kSamplerBinding2D = 0, kSamplerBinding3D = 32, kSamplerBindingCube = 64;

// Layout of the uniform block (set 0, binding 0). Mirrored by the GLSL preamble in gpu_shader.cpp.
struct alignas(16) SystemConstants {
    float float_constants[2 * kFloatConstantsPerStage][4];  // vertex 0..255, pixel 256..511
    uint32_t bool_constants[8];                              // 256 bits
    uint32_t loop_constants[32];
    float ndc_scale[4];
    float ndc_offset[4];
    uint32_t flags[4];        // x: alpha test func (0 never .. 7 always), enable in bit 8, pixel position in bit 9 with its register in bits 16..23; y, z: window offset; w: samples per pixel (x, y << 8)
    float alpha_ref[4];       // x: reference
    uint32_t vertex_fetch[kVertexFetchConstants][4];  // guest dword address, size in dwords, host word offset, 0
};

struct GlslShader : xe::gpu::Shader {
    using Shader::Shader;
    struct Translation : xe::gpu::Shader::Translation {
        Translation(Shader& s, uint64_t m) : xe::gpu::Shader::Translation(s, m) {}
    };
    xe::gpu::Shader::Translation* CreateTranslationInstance(uint64_t modification) override {
        return new Translation(*this, modification);
    }
};

// Parses and translates one shader. Returns null when the microcode cannot be translated. `type` 0 vertex, 1 pixel.
// `ucode` is in guest (big-endian) byte order.
struct TranslatedShader {
    std::unique_ptr<GlslShader> shader;
    std::string glsl;
    std::string disassembly;
    struct Sampler { uint32_t fetch_constant; uint32_t dimension; };  // dimension: 0 1D, 1 2D, 2 3D, 3 cube
    std::vector<Sampler> samplers;
    uint64_t hash = 0;
};
std::unique_ptr<TranslatedShader> TranslateShader(uint32_t type, const uint32_t* ucode, uint32_t dword_count);

}  // namespace tov::gpu
