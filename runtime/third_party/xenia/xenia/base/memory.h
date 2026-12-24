#pragma once
#include <cstdint>
#include <cstring>
namespace xe {
inline void copy_and_swap(uint32_t* dst, const uint32_t* src, size_t count) {
    for (size_t i = 0; i < count; ++i) dst[i] = __builtin_bswap32(src[i]);
}
inline void copy_and_swap(uint16_t* dst, const uint16_t* src, size_t count) {
    for (size_t i = 0; i < count; ++i) dst[i] = __builtin_bswap16(src[i]);
}
}  // namespace xe
