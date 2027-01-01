// Guest index buffers, converted into host order straight into upload memory (written once, never read back).
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace tov::gpu {

// `endian` is the fetch's xenos::Endian: 0 none, 1 8-in-16, 2 8-in-32, 3 16-in-32. The two 32-bit modes exchange the halves
// of each aligned word, so a 16-bit index is then read from its neighbour. `reset` is the guest's restart index, which
// becomes Vulkan's all-ones value; pass 0xFFFF to leave the indices as they are.
inline void CopyIndices16(uint16_t* dst, const uint8_t* guest, uint32_t guest_base, size_t count, uint32_t endian, uint16_t reset) {
    const bool swap = endian == 1 || endian == 2;
    const uintptr_t flip = endian >= 2 ? 2 : 0;
    const auto run = [&](auto&& load) {
        if (reset == 0xFFFF) {
            for (size_t i = 0; i < count; ++i) dst[i] = load(i);
        } else {
            for (size_t i = 0; i < count; ++i) {
                const uint16_t v = load(i);
                dst[i] = v == reset ? uint16_t(0xFFFF) : v;
            }
        }
    };
    const auto at = [&](ptrdiff_t offset) {
        uint16_t v;
        memcpy(&v, guest + offset, 2);
        return v;
    };
    // Loops with a fixed form each, so that the compiler vectorizes the usual ones.
    if (!flip && swap) run([&](size_t i) { return uint16_t(__builtin_bswap16(at(2 * i))); });
    else if (!flip) run([&](size_t i) { return at(2 * i); });
    else
        run([&](size_t i) {
            const uint32_t address = guest_base + uint32_t(2 * i);
            const uint16_t v = at(int32_t((address ^ flip) - guest_base));  // can be 2 bytes before `guest`
            return swap ? uint16_t(__builtin_bswap16(v)) : v;
        });
}

}  // namespace tov::gpu
