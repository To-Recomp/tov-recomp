// Replacement for xenia/base/math.h (only what the vendored GPU headers use).
#pragma once
#include <bit>
#include <cstddef>
#include <cstdint>
#include <type_traits>
namespace xe {
template <typename T, size_t N>
constexpr size_t countof(const T (&)[N]) { return N; }
template <typename T>
inline int bit_count(T v) { return std::popcount(static_cast<std::make_unsigned_t<T>>(v)); }
template <typename T>
inline T log2_floor(T v) { return T(std::bit_width(static_cast<std::make_unsigned_t<T>>(v)) - 1); }
template <typename T>
inline T log2_ceil(T v) { return v <= 1 ? T(0) : T(std::bit_width(static_cast<std::make_unsigned_t<T>>(v - 1))); }
template <typename T>
inline T next_pow2(T v) { return v <= 1 ? T(1) : T(std::bit_ceil(static_cast<std::make_unsigned_t<T>>(v))); }
template <typename T>
constexpr T align(T value, T alignment) { return (value + alignment - 1) / alignment * alignment; }
template <typename T>
constexpr T round_up(T value, T multiple) { return align(value, multiple); }
template <typename T, typename V>
constexpr T clamp(T v, V lo, V hi) { return v < lo ? T(lo) : (v > hi ? T(hi) : v); }
}  // namespace xe
