// XMA audio hardware: context array, register window and the decoder behind it. GPL v3, see ../../LICENSE.
#pragma once
#include <cstdint>

namespace tov::xma {

// Sets up the context array and the register window; the guest reads the array address at start-up, so call it before running guest code.
void Init();
// XMACreateContext: a 64-byte context block of the hardware context array (0 when none is free or XMA support is not built in).
uint32_t AllocateContext();
// XMAReleaseContext
void ReleaseContext(uint32_t guest_context);

}  // namespace tov::xma
