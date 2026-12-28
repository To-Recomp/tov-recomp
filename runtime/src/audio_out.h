// Host audio output for the frames the guest submits to the render driver. GPL v3, see ../../LICENSE.
#pragma once
#include <cstdint>

namespace tov::audio {

// One render-driver frame: 256 samples of 6 channels (front left/right, centre, LFE, surround left/right), 32-bit floats,
// guest byte order. Mixed down to stereo and queued on the host output.
void SubmitFrame(uint32_t guest_samples);

}  // namespace tov::audio
