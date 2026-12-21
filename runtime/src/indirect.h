// Force-included into every generated source file (see CMakeLists.txt): routes indirect guest calls through the runtime
// so that a call to an address with no recompiled function is reported instead of crashing. GPL v3, see ../../LICENSE.
#pragma once
#include <cstdint>
#include <type_traits>
struct PPCContext;
namespace tov {
void CallIndirect(PPCContext& ctx, uint8_t* base, uint32_t target);

// divw/divwu/divd/divdu: the PowerPC result of a division by zero (or INT_MIN / -1) is undefined and never traps, while
// the x86 division faults. xenon_prepare.py rewrites the generated divisions to call this.
template <typename T>
inline T Div(T a, T b) {
    if (b == 0) return 0;
    if constexpr (static_cast<T>(-1) < 0) {
        if (b == static_cast<T>(-1)) return static_cast<T>(0 - static_cast<std::make_unsigned_t<T>>(a));
    }
    return a / b;
}
}
