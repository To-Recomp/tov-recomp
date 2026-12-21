// Force-included into every generated source file (see CMakeLists.txt): routes indirect guest calls through the runtime
// so that a call to an address with no recompiled function is reported instead of crashing. GPL v3, see ../../LICENSE.
#pragma once
#include <cstdint>
struct PPCContext;
namespace tov {
void CallIndirect(PPCContext& ctx, uint8_t* base, uint32_t target);
}
