// Replacement for xenia/base/byte_order.h.
#pragma once
#include <cstdint>
namespace xe {
inline uint16_t byte_swap(uint16_t v) { return __builtin_bswap16(v); }
inline uint32_t byte_swap(uint32_t v) { return __builtin_bswap32(v); }
inline uint64_t byte_swap(uint64_t v) { return __builtin_bswap64(v); }
inline int32_t byte_swap(int32_t v) { return int32_t(__builtin_bswap32(uint32_t(v))); }
}  // namespace xe
namespace xe {
template <typename T>
using le = T;  // host is little endian
using fourcc_t = uint32_t;
constexpr fourcc_t make_fourcc(const char (&s)[5]) {
    return (uint32_t(uint8_t(s[0])) << 24) | (uint32_t(uint8_t(s[1])) << 16) | (uint32_t(uint8_t(s[2])) << 8) | uint8_t(s[3]);
}
}  // namespace xe
using xe::fourcc_t;
using xe::make_fourcc;
