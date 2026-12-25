# 0002: Vulkan renderer and Xenos emulation approach

Status: accepted (M1). The owner chose Vulkan on 2026-12-21.

## Context

The recompiled Xbox 360 program talks to the GPU the way the console does: it writes PM4 packets into a ring buffer in guest memory, programs Xenos registers, points the GPU at microcode shaders and textures in guest memory, and presents through a swap packet. The recompiled code issues no D3D call the host could intercept at a higher level, so the host must consume the command stream itself.

## Decision

1. **API**: Vulkan 1.3, window and swapchain through SDL3. One backend, no abstraction layer for other APIs.
2. **Command processor**: one host thread polls the ring buffer and the indirect buffers, keeps the Xenos register file and a tracked pipeline state, writes the read pointer back, and handles fences (`EVENT_WRITE_SHD`), `WAIT_REG_MEM`, `MEM_WRITE`, interrupts (delivered on the CPU the packet names) and the swap packet. A swap presents the last resolved front buffer.
3. **Shaders**: Xenos microcode is parsed and translated to GLSL, compiled in process with a static glslang to SPIR-V, and cached on disk per shader under a hash of the GLSL text. The game needs no shader tool installed.
4. **Textures**: untiled and converted on the host from guest memory (DXT1/3/5, DXT5A, 8888, 565 and the other formats the game uses) into Vulkan images; unsupported formats are logged, not guessed.
5. **EDRAM**: not emulated as memory. Render targets and depth surfaces are host images keyed by EDRAM base and sample pitch; MSAA surfaces are supersampled so a 4x draw and a 1x resolve of one EDRAM area meet in one image. Resolves copy those images to the guest-visible textures and front buffer.
6. **Diagnostics**: tracing, shader dumps, per-frame draw range restriction and screenshot hooks are environment variables read by the runtime (`docs/runtime.md`).

## Consequences

- The shortcut in 5 is exact only while the game keeps the same layout for the same EDRAM area. Known gaps: no mip levels, aliasing only between layouts of equal sample pitch, no depth resolves, no memexport, gamma not applied. They are tracked in issue #52 and are fixed when a scene shows a defect that leads to one.
- Translating to GLSL (rather than emitting SPIR-V directly) costs a compile step per new shader, hidden by the cache, and keeps the translation readable in dumps.
- glslang is a build dependency (`tools/build_glslang.sh`), not a runtime one.
- The renderer is Linux-tested only so far; Windows follows the same Vulkan and SDL3 path but is untested.
