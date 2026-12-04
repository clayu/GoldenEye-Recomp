// ge - OpenXR headset output.
#pragma once

namespace ge::vr {
// Start the VR output thread if ge_vr_enable is set. Safe to call repeatedly;
// only the first call after the runtime is up does anything.
void StartIfEnabled();
}  // namespace ge::vr
