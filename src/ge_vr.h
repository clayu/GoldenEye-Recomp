// ge - OpenXR headset output.
#pragma once

#include <cstdint>
#include <string>

namespace ge::vr {

// Start the VR output thread if ge_vr_enable is set. Safe to call repeatedly;
// only the first call after the runtime is up does anything.
void StartIfEnabled();

// True once the headset session is running and producing poses.
bool IsActive();

// Head orientation in the VR reference space, as yaw/pitch/roll in degrees
// (yaw: positive = turned left; pitch: positive = looking up). Returns false
// if no pose is available.
bool GetHeadAngles(float& yaw_deg, float& pitch_deg, float& roll_deg);

// Called once per game tick by the camera hook. immersive = the game camera is
// being driven by the head this tick (gameplay); otherwise the image is shown
// on the virtual screen. yaw/pitch are the head angles the camera was set
// from; fov_v_deg is the vertical field of view the game renders with.
void SetTickRenderState(bool immersive, float yaw_deg, float pitch_deg, float fov_v_deg);
// Crosshair position written this tick (screen-normalised, +X right, +Y down),
// shown as a reticle in the headset for the matching frame.
void SetTickCrosshair(bool valid, float x, float y);
// Stereo: which eye the next rendered frame is for (-1 = mono, 0 = left,
// 1 = right). Set by the render hooks around each render pass.
void SetRenderEye(int eye);
// Whether to render once per eye this tick, and the camera offset to use.
bool StereoWanted();
// Half the eye separation in game units (the camera moves +/- this).
float HalfEyeSeparationGameUnits();
// Extra pitch (degrees, + = up) added to the controller's aim ray.
float AimPitchOffset();

// Called from the guest swap hook: the frame just submitted was rendered with
// the most recent tick's state. actual_fov_v_deg is the vertical FOV read
// from the game at swap time (0 = unknown, keep the tick's value); the pitch
// likewise replaces the head pitch when the game clamped it.
void OnGuestSwap(float actual_fov_v_deg, bool have_pitch, float actual_pitch_deg);

// Settings the camera hook needs: whether head tracking should drive the
// camera, and the vertical field of view (degrees) to render with.
bool ImmersiveWanted();
float ImmersiveFov();
// Seated recline in degrees (+ = leaning back), subtracted from head pitch.
float ReclineDeg();
// Whether auto-aim stays on during head-tracked play.
bool AutoAimWanted();

// Touch controllers mapped onto an Xbox 360 pad (XInput button bits, sticks
// -32768..32767 with +Y up, triggers 0..255).
struct PadState {
  bool valid = false;
  uint16_t buttons = 0;
  uint8_t lt = 0, rt = 0;
  int16_t lx = 0, ly = 0, rx = 0, ry = 0;
};
// Latest controller state; false if the controllers aren't available.
bool GetPad(PadState& out);

// Right-hand aim direction in the VR reference space, as yaw/pitch in degrees
// (same conventions as GetHeadAngles). False if unavailable or motion aim is
// switched off.
bool GetHandAimAngles(float& yaw_deg, float& pitch_deg);
// Flip the vertical crosshair direction if the game's convention is reversed.
bool AimFlipY();

// Debug: capture the next frame tagged `eye` (0/1, or -1 mono) to a PPM file,
// on the GPU thread right after its swap.
void RequestEyeShot(int eye, const std::string& path);
// Debug: capture the next left frame and the right frame right after it.
void RequestEyePair(const std::string& left_path, const std::string& right_path);

}  // namespace ge::vr
