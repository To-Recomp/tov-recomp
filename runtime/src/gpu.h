// Xenos command processor. GPL v3, see ../../LICENSE.
#pragma once
#include <cstdint>

namespace tov::gpu {

// Called by the Vd* imports.
void InitializeRingBuffer(uint32_t guest_base, uint32_t size_log2);
void EnableWriteBack(uint32_t guest_ptr);
// Guest function called with (source, user data) for CP interrupts (source 1); vblank uses source 0.
void SetInterruptCallback(uint32_t function, uint32_t user_data);
// Starts the command-processor thread once the ring buffer is known (idempotent).
void Start();

// Guest address of the GPU's write-pointer register (CP_RB_WPTR) in the memory-mapped register window.
constexpr uint32_t kRegisterWindow = 0x7FC80000;
constexpr uint32_t kWptrRegister = kRegisterWindow + 0x714;

// Number of swaps processed so far (frames presented).
uint64_t SwapCount();

}  // namespace tov::gpu
