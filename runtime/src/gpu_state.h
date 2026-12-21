// Xenos register file and address helpers shared by the command processor and the renderer. GPL v3, see ../../LICENSE.
#pragma once
#include <cstdint>
#include <cstring>

#include "xenia/gpu/registers.h"
#include "xenia/gpu/xenos.h"

namespace tov::gpu {

constexpr uint32_t kRegisterCount = 0x5003;
extern uint32_t g_regs[kRegisterCount];

template <typename T>
inline T Reg(uint32_t index) {
    static_assert(sizeof(T) == 4);
    T v;
    memcpy(&v, &g_regs[index], 4);
    return v;
}

// Guest address of a GPU physical address (the physical aperture is mapped at 0xA0000000).
inline uint32_t GpuAddr(uint32_t phys) { return 0xA0000000u | (phys & 0x1FFFFFFFu); }

}  // namespace tov::gpu
