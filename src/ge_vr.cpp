// ge - OpenXR output (Quest 3 via WiVRn on Linux).
//
// Milestone 1: show the guest image in the headset on a virtual screen (an
// OpenXR quad layer). This proves the PC -> runtime -> headset path without
// touching the SDK renderer: a dedicated thread owns its own OpenXR session and
// Vulkan device, takes the presented guest image each frame and uploads it to
// the headset swapchain.
//
// Enable with ge_vr_enable=true and launch with XR_RUNTIME_JSON pointing at the
// runtime manifest (WiVRn).

#include "ge_vr.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <atomic>
#include <utility>
#include <deque>
#include <string>
#include <mutex>
#include <cmath>
#include <chrono>
#include <cstdint>
#include <cstring>
#if !defined(_WIN32)
#include <dlfcn.h>
#include <unistd.h>
#endif
#include <thread>
#include <vector>
#include <filesystem>
#include <fstream>
#include <sstream>

// TrueType rasterizer for the message panel (ImGui's copy, compiled static here).
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include "imstb_truetype.h"

// The SDK's Vulkan setup header first, so every Vulkan include in this file
// sees the same configuration (no prototypes, beta extensions, ...).
#include <rex/ui/vulkan/api.h>
#define XR_USE_GRAPHICS_API_VULKAN
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#if defined(_WIN32)
#include <vulkan/vulkan_win32.h>
#endif

// GPU frame sharing between the game's Vulkan device and the headset's uses
// exported memory and a timeline semaphore: Win32 handles on Windows, file
// descriptors elsewhere.
namespace {
#if defined(_WIN32)
using ShareHandle = HANDLE;
constexpr ShareHandle kNoShareHandle = nullptr;
constexpr VkExternalMemoryHandleTypeFlagBits kShareMemHandle =
    VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
constexpr VkExternalSemaphoreHandleTypeFlagBits kShareSemHandle =
    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
constexpr const char* kShareMemExt = "VK_KHR_external_memory_win32";
constexpr const char* kShareSemExt = "VK_KHR_external_semaphore_win32";
#else
using ShareHandle = int;
constexpr ShareHandle kNoShareHandle = -1;
constexpr VkExternalMemoryHandleTypeFlagBits kShareMemHandle =
    VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
constexpr VkExternalSemaphoreHandleTypeFlagBits kShareSemHandle =
    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
constexpr const char* kShareMemExt = "VK_KHR_external_memory_fd";
constexpr const char* kShareSemExt = "VK_KHR_external_semaphore_fd";
#endif
}  // namespace

#include <rex/cvar.h>
#include <rex/graphics/command_processor.h>
#include <rex/graphics/graphics_system.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/ui/presenter.h>
#include <rex/ui/vulkan/device.h>
#include <rex/ui/vulkan/instance.h>

REXCVAR_DEFINE_BOOL(ge_vr_enable, false, "VR", "Output to an OpenXR headset (restart required)");
REXCVAR_DEFINE_BOOL(ge_vr_restart, false, "VR",
                    "Set to true to rebuild the VR session now (it resets itself to false)");
REXCVAR_DEFINE_DOUBLE(ge_vr_screen_distance, 2.0, "VR",
                      "Virtual screen distance in metres (screen mode)");
REXCVAR_DEFINE_DOUBLE(ge_vr_screen_width, 2.4, "VR", "Virtual screen width in metres (screen mode)");
REXCVAR_DEFINE_BOOL(ge_vr_immersive, true, "VR",
                    "Drive the game camera from head tracking during gameplay (else always screen)");
REXCVAR_DEFINE_DOUBLE(ge_vr_fov, 80.0, "VR",
                      "Vertical field of view (degrees) the game renders with in immersive mode");
REXCVAR_DEFINE_DOUBLE(ge_vr_vertical_offset, 0.0, "VR",
                      "Shift (degrees, + = up) of the declared image frustum, to centre the "
                      "game's view vertically in the headset");
REXCVAR_DEFINE_INT32(ge_vr_capture_delay_ms, 6, "VR",
                     "Wait this long after a guest frame is displayed before capturing it, so the "
                     "presenter has finished writing it");
REXCVAR_DEFINE_BOOL(ge_vr_replay_test, false, "VR/Debug",
                    "Run stereo frame replay without head-tracked play (performance testing)");
REXCVAR_DEFINE_BOOL(ge_vr_stereo, true, "VR",
                    "Render the 3D view once per eye each tick (true stereo)");
REXCVAR_DEFINE_DOUBLE(ge_vr_ipd_mm, 64.0, "VR", "Eye separation (IPD) in millimetres");
REXCVAR_DEFINE_BOOL(ge_vr_debug_log, false, "VR",
                    "VR diagnostic logging: stereo pairing, frame jumps and hitches, mode "
                    "switches");
REXCVAR_DEFINE_DOUBLE(ge_vr_world_scale, 28.0, "VR",
                      "Game units per metre, for the eye separation (larger = stronger depth)");
REXCVAR_DEFINE_BOOL(ge_vr_motion_aim, true, "VR",
                    "Aim the gun with the right controller instead of the view centre");
REXCVAR_DEFINE_DOUBLE(ge_vr_aim_fov, 0.0, "VR",
                      "Override the vertical FOV (degrees) the game uses to turn the crosshair into "
                      "a shot direction; 0 = read it from the game's camera (normally 60)");
REXCVAR_DEFINE_DOUBLE(ge_vr_aim_aspect, 0.0, "VR",
                      "Override the aspect the game uses for the shot direction; 0 = from its camera");
REXCVAR_DEFINE_BOOL(ge_vr_aim_smooth, true, "VR",
                    "Smooth controller jitter in the aim (adaptive: strong when still, light when moving)");
REXCVAR_DEFINE_DOUBLE(ge_vr_aim_smooth_min_hz, 1.0, "VR",
                      "Aim smoothing cutoff when the hand is still (Hz; lower = steadier, laggier)");
REXCVAR_DEFINE_DOUBLE(ge_vr_aim_smooth_beta, 0.15, "VR",
                      "How fast smoothing relaxes with hand speed (Hz per deg/s; higher = less lag)");
REXCVAR_DEFINE_BOOL(ge_vr_aim_flip_y, false, "VR", "Reverse the vertical motion-aim direction");
REXCVAR_DEFINE_DOUBLE(ge_vr_aim_pitch_offset, 0.0, "VR",
                      "Tilt (degrees, + = up) added to the controller's aim ray");
REXCVAR_DEFINE_DOUBLE(ge_vr_hud_scale, 0.8, "VR",
                      "Head-tracked play: scale the HUD (text, ammo, health) toward the centre "
                      "of the view; 1 = the game's own placement");
REXCVAR_DEFINE_BOOL(ge_vr_msg_panel, false, "VR",
                    "Developer tool: show the text of ./ge_msg (and ge_type.py input) on a panel in the headset");
REXCVAR_DEFINE_BOOL(ge_vr_msg_on_hand, false, "VR",
                    "Attach the message panel to the left controller instead of placing it low "
                    "in front of you (visible when you look down)");
REXCVAR_DEFINE_DOUBLE(ge_vr_msg_down, 0.55, "VR",
                      "Message panel (look-down mode): metres below eye height");
REXCVAR_DEFINE_DOUBLE(ge_vr_msg_forward, 0.45, "VR",
                      "Message panel (look-down mode): metres in front of you");
REXCVAR_DEFINE_DOUBLE(ge_vr_msg_y, -0.10, "VR",
                      "Message panel height relative to the left controller, metres (negative = below)");
REXCVAR_DEFINE_DOUBLE(ge_vr_msg_z, 0.0, "VR",
                      "Message panel offset along the controller, metres (negative = forward)");
REXCVAR_DEFINE_DOUBLE(ge_vr_msg_tilt, -40.0, "VR",
                      "Message panel tilt in degrees (negative faces it up toward the eyes)");
REXCVAR_DEFINE_DOUBLE(ge_vr_msg_width, 0.42, "VR", "Message panel width in metres");
REXCVAR_DEFINE_BOOL(ge_vr_reticle, true, "VR", "Show a reticle where the gun is aimed");
REXCVAR_DEFINE_DOUBLE(ge_vr_reticle_size, 1.0, "VR", "Reticle size in degrees");
REXCVAR_DEFINE_BOOL(ge_vr_aim_parallax, true, "VR",
                    "Correct motion aim for the hand's offset from the eyes, using the "
                    "measured depth under the crosshair");
REXCVAR_DEFINE_BOOL(ge_vr_reticle_auto_depth, true, "VR",
                    "Place the reticle at the depth of the surface under the crosshair, "
                    "measured from the stereo pair (falls back to ge_vr_reticle_distance)");
REXCVAR_DEFINE_DOUBLE(ge_vr_reticle_distance, 500.0, "VR",
                      "Reticle distance in metres. The game image is mono (perceived at "
                      "infinity), so the reticle must be far away too or each eye sees it offset");
REXCVAR_DEFINE_BOOL(ge_vr_auto_aim, false, "VR",
                    "Keep the game's auto-aim on during head-tracked play (off: it pulls the crosshair away from the hand)");
REXCVAR_DEFINE_DOUBLE(ge_vr_recline, 0.0, "VR",
                      "Seated recline (degrees, + = leaning back): the game horizon is placed this "
                      "far above the real one so you can look ahead comfortably while reclined");
REXCVAR_DEFINE_DOUBLE(ge_vr_fov_correction, 1.0, "VR",
                      "Scale applied to the declared image FOV if the world swims when turning");

// From <rex/ui/vulkan/presenter.h> (not included: it drags in third-party
// headers the title build doesn't have).
// Accessor functions, not the hook variables: on Windows the runtime is a DLL,
// which exports functions but not data.
namespace rex::ui::vulkan {
using GuestOutputRefreshedFn = void (*)(const VulkanDevice* device, VkImage image,
                                        VkFormat format, VkImageLayout layout,
                                        VkPipelineStageFlags stage, VkAccessFlags access,
                                        uint32_t width, uint32_t height);
void SetGuestOutputRefreshedCallback(GuestOutputRefreshedFn fn);
bool HasGuestOutputRefreshedCallback();
}  // namespace rex::ui::vulkan

namespace ge::vr {
namespace {

// Vulkan loader entry point (libvulkan.so.1 / vulkan-1.dll, loaded at runtime).
PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr_ = nullptr;

// Head pose published by the VR thread (latest located view orientation).
struct HeadState {
  float yaw = 0, pitch = 0, roll = 0;
  bool valid = false;
};
// Render state for one game tick / presented frame.
struct RenderState {
  bool immersive = false;
  float yaw = 0, pitch = 0, fov_v = 60;
  bool crosshair = false;
  float cx = 0, cy = 0;
  int eye = -1;  // -1 mono, 0 left, 1 right
};
std::mutex g_state_mutex;
HeadState g_head;
RenderState g_tick_state;  // written every tick by the camera hook
// Guest swaps queue the state their frame was rendered with; the command
// processor pops one entry as each swap reaches the renderer, so g_host_state
// is exactly the state of the frame currently displayed.
std::deque<RenderState> g_swap_queue;
RenderState g_host_state;
std::atomic<uint64_t> g_host_seq{0};
std::atomic<bool> g_active{false};
PadState g_pad;  // guarded by g_state_mutex
// One Euro filter (Casiez et al.) for the aim ray: an adaptive low-pass whose
// cutoff rises with angular speed, so jitter at rest is removed without
// adding noticeable lag to fast movements.
struct AimSmoother {
  bool init = false;
  float d[3] = {0, 0, -1};  // filtered direction
  float p[3] = {0, 0, 0};   // filtered hand position
  float raw[3] = {0, 0, -1}; // previous raw direction
  float speed = 0;          // filtered angular speed, deg/s
  std::chrono::steady_clock::time_point t;
  static float Alpha(float hz, float dt) {
    const float tau = 1.f / (6.2831853f * hz);
    return 1.f / (1.f + tau / dt);
  }
  void Reset() { init = false; }
  void Apply(float dir[3], float pos[3], bool have_pos, float min_hz, float beta) {
    const auto now = std::chrono::steady_clock::now();
    if (!init) {
      for (int i = 0; i < 3; ++i) { d[i] = raw[i] = dir[i]; p[i] = pos[i]; }
      speed = 0;
      t = now;
      init = true;
      return;
    }
    float dt = std::chrono::duration<float>(now - t).count();
    t = now;
    if (dt <= 0.f || dt > 0.25f) {  // stall or first frame after a gap: snap
      for (int i = 0; i < 3; ++i) { d[i] = raw[i] = dir[i]; p[i] = pos[i]; }
      speed = 0;
      return;
    }
    // Angular speed of the raw ray between frames.
    const float dot =
        std::fmax(-1.f, std::fmin(1.f, dir[0] * raw[0] + dir[1] * raw[1] + dir[2] * raw[2]));
    for (int i = 0; i < 3; ++i) raw[i] = dir[i];
    const float raw_speed = std::acos(dot) * 57.29578f / dt;
    const float as = Alpha(1.f, dt);
    speed += as * (raw_speed - speed);
    const float a = Alpha(min_hz + beta * speed, dt);
    float len = 0;
    for (int i = 0; i < 3; ++i) {
      d[i] += a * (dir[i] - d[i]);
      len += d[i] * d[i];
    }
    len = std::sqrt(len);
    for (int i = 0; i < 3; ++i) d[i] /= (len > 1e-6f ? len : 1.f);
    if (have_pos) {
      for (int i = 0; i < 3; ++i) p[i] += a * (pos[i] - p[i]);
    }
    for (int i = 0; i < 3; ++i) { dir[i] = d[i]; if (have_pos) pos[i] = p[i]; }
  }
};

struct HandAim {
  float yaw = 0, pitch = 0;
  bool valid = false;
  // Ray origin/direction and the eyes' midpoint, in the local space (metres).
  bool have_pos = false;
  float hx = 0, hy = 0, hz = 0;  // hand
  float dx = 0, dy = 0, dz = -1;  // unit aim direction
  float ex = 0, ey = 0, ez = 0;  // eyes
};
HandAim g_hand_aim;  // guarded by g_state_mutex

// ===========================================================================
// GPU frame sharing. The SDK calls OnGuestOutputRefreshed on its GPU thread
// right after each frame's final image is written. We blit it (10-bit ->
// 8-bit, the VR swapchain's channel order) into one of three images exported
// to the VR device, and signal an exported timeline semaphore with a frame
// number. The VR thread imports both, waits on the GPU for that number and
// copies the image into the headset swapchain: no CPU readback, and each
// image carries exactly the state of the frame it came from.
// ===========================================================================
constexpr int kShareSlots = 4;  // two eyes x two in flight
struct SharedFrame {
  uint64_t value = 0;  // timeline value signalled when the copy completes
  int slot = -1;
  RenderState state;
  uint32_t width = 0, height = 0;
  uint64_t generation = 0;  // bumps when the shared images are recreated
};
struct ShareExports {
  bool ready = false;
  ShareHandle mem_handle[kShareSlots] = {kNoShareHandle, kNoShareHandle, kNoShareHandle,
                                        kNoShareHandle};
  VkDeviceSize mem_size[kShareSlots] = {};
  ShareHandle sem_handle = kNoShareHandle;
  uint32_t width = 0, height = 0;
  VkFormat format = VK_FORMAT_UNDEFINED;
  uint64_t generation = 0;
};
std::mutex g_share_mutex;
ShareExports g_share_exports;   // guarded by g_share_mutex
SharedFrame g_share_latest;     // guarded by g_share_mutex (newest frame, any eye)
SharedFrame g_share_eye[2];     // guarded by g_share_mutex (newest frame per eye)
std::atomic<int> g_share_format{VK_FORMAT_R8G8B8A8_UNORM};  // set by the VR side
std::atomic<bool> g_share_failed{false};

struct Producer {
  bool ready = false;
  VkDevice dev = VK_NULL_HANDLE;
  VkPhysicalDevice phys = VK_NULL_HANDLE;
  uint32_t family = 0;
  const rex::ui::vulkan::VulkanDevice* sdk = nullptr;
  PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties = nullptr;
  PFN_vkCreateImage CreateImage = nullptr;
  PFN_vkDestroyImage DestroyImage = nullptr;
  PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements = nullptr;
  PFN_vkAllocateMemory AllocateMemory = nullptr;
  PFN_vkFreeMemory FreeMemory = nullptr;
  PFN_vkBindImageMemory BindImageMemory = nullptr;
#if defined(_WIN32)
  PFN_vkGetMemoryWin32HandleKHR GetMemoryWin32HandleKHR = nullptr;
  PFN_vkGetSemaphoreWin32HandleKHR GetSemaphoreWin32HandleKHR = nullptr;
#else
  PFN_vkGetMemoryFdKHR GetMemoryFdKHR = nullptr;
  PFN_vkGetSemaphoreFdKHR GetSemaphoreFdKHR = nullptr;
#endif
  PFN_vkCreateSemaphore CreateSemaphore = nullptr;
  PFN_vkCreateCommandPool CreateCommandPool = nullptr;
  PFN_vkAllocateCommandBuffers AllocateCommandBuffers = nullptr;
  PFN_vkCreateFence CreateFence = nullptr;
  PFN_vkWaitForFences WaitForFences = nullptr;
  PFN_vkResetFences ResetFences = nullptr;
  PFN_vkResetCommandBuffer ResetCommandBuffer = nullptr;
  PFN_vkBeginCommandBuffer BeginCommandBuffer = nullptr;
  PFN_vkEndCommandBuffer EndCommandBuffer = nullptr;
  PFN_vkCmdPipelineBarrier CmdPipelineBarrier = nullptr;
  PFN_vkCmdBlitImage CmdBlitImage = nullptr;
  PFN_vkQueueSubmit QueueSubmit = nullptr;
  PFN_vkCreateBuffer CreateBuffer = nullptr;
  PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements = nullptr;
  PFN_vkBindBufferMemory BindBufferMemory = nullptr;
  PFN_vkMapMemory MapMemory = nullptr;
  PFN_vkCmdCopyImageToBuffer CmdCopyImageToBuffer = nullptr;
  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cmd[kShareSlots] = {};
  VkFence fence[kShareSlots] = {};
  bool fence_pending[kShareSlots] = {};
  VkImage img[kShareSlots] = {};
  VkDeviceMemory mem[kShareSlots] = {};
  VkSemaphore timeline = VK_NULL_HANDLE;
  uint32_t width = 0, height = 0;
  VkFormat format = VK_FORMAT_UNDEFINED;
  uint64_t value = 0;
  uint64_t generation = 0;
};
Producer g_prod;

bool LoadVulkanLoader();

bool ProducerInit(const rex::ui::vulkan::VulkanDevice* device) {
  if (!vkGetInstanceProcAddr_ && !LoadVulkanLoader()) return false;
  Producer& p = g_prod;
  p.sdk = device;
  p.dev = device->device();
  p.phys = device->physical_device();
  p.family = device->queue_family_graphics_compute();
  VkInstance inst = device->vulkan_instance()->instance();
  auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
      vkGetInstanceProcAddr_(inst, "vkGetDeviceProcAddr"));
  p.GetPhysicalDeviceMemoryProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
      vkGetInstanceProcAddr_(inst, "vkGetPhysicalDeviceMemoryProperties"));
  if (!gdpa || !p.GetPhysicalDeviceMemoryProperties) return false;
#define GE_P(name) \
  p.name = reinterpret_cast<PFN_vk##name>(gdpa(p.dev, "vk" #name)); \
  if (!p.name) { REXLOG_ERROR("GEVR share: missing vk{}", #name); return false; }
  GE_P(CreateImage) GE_P(DestroyImage) GE_P(GetImageMemoryRequirements) GE_P(AllocateMemory)
  GE_P(FreeMemory) GE_P(BindImageMemory) GE_P(CreateSemaphore)
#if defined(_WIN32)
  GE_P(GetMemoryWin32HandleKHR) GE_P(GetSemaphoreWin32HandleKHR)
#else
  GE_P(GetMemoryFdKHR) GE_P(GetSemaphoreFdKHR)
#endif
  GE_P(CreateCommandPool) GE_P(AllocateCommandBuffers) GE_P(CreateFence)
  GE_P(WaitForFences) GE_P(ResetFences) GE_P(ResetCommandBuffer) GE_P(BeginCommandBuffer)
  GE_P(EndCommandBuffer) GE_P(CmdPipelineBarrier) GE_P(CmdBlitImage) GE_P(QueueSubmit)
  GE_P(CreateBuffer) GE_P(GetBufferMemoryRequirements) GE_P(BindBufferMemory) GE_P(MapMemory)
  GE_P(CmdCopyImageToBuffer)
#undef GE_P
  VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  cpci.queueFamilyIndex = p.family;
  if (p.CreateCommandPool(p.dev, &cpci, nullptr, &p.pool) != VK_SUCCESS) return false;
  VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cbai.commandPool = p.pool;
  cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cbai.commandBufferCount = kShareSlots;
  if (p.AllocateCommandBuffers(p.dev, &cbai, p.cmd) != VK_SUCCESS) return false;
  for (int i = 0; i < kShareSlots; ++i) {
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (p.CreateFence(p.dev, &fci, nullptr, &p.fence[i]) != VK_SUCCESS) return false;
  }
  VkExportSemaphoreCreateInfo esci{VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO};
  esci.handleTypes = kShareSemHandle;
  VkSemaphoreTypeCreateInfo stci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
  stci.pNext = &esci;
  stci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
  stci.initialValue = 0;
  VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
  sci.pNext = &stci;
  if (p.CreateSemaphore(p.dev, &sci, nullptr, &p.timeline) != VK_SUCCESS) return false;
  ShareHandle sem_handle = kNoShareHandle;
#if defined(_WIN32)
  VkSemaphoreGetWin32HandleInfoKHR sghi{VK_STRUCTURE_TYPE_SEMAPHORE_GET_WIN32_HANDLE_INFO_KHR};
  sghi.semaphore = p.timeline;
  sghi.handleType = kShareSemHandle;
  if (p.GetSemaphoreWin32HandleKHR(p.dev, &sghi, &sem_handle) != VK_SUCCESS) return false;
#else
  VkSemaphoreGetFdInfoKHR sgfi{VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR};
  sgfi.semaphore = p.timeline;
  sgfi.handleType = kShareSemHandle;
  if (p.GetSemaphoreFdKHR(p.dev, &sgfi, &sem_handle) != VK_SUCCESS) return false;
#endif
  {
    std::lock_guard<std::mutex> lock(g_share_mutex);
    g_share_exports.sem_handle = sem_handle;
  }
  p.ready = true;
  REXLOG_INFO("GEVR share: producer ready");
  return true;
}

bool ProducerCreateImages(uint32_t w, uint32_t h) {
  Producer& p = g_prod;
  for (int i = 0; i < kShareSlots; ++i) {
    if (p.fence_pending[i]) {
      p.WaitForFences(p.dev, 1, &p.fence[i], VK_TRUE, UINT64_MAX);
      p.ResetFences(p.dev, 1, &p.fence[i]);
      p.fence_pending[i] = false;
    }
    // The previous images may still be imported by the VR side; leak them
    // (sizes change rarely) rather than free memory still in use there.
    p.img[i] = VK_NULL_HANDLE;
    p.mem[i] = VK_NULL_HANDLE;
  }
  const VkFormat fmt = static_cast<VkFormat>(g_share_format.load());
  VkPhysicalDeviceMemoryProperties mp;
  p.GetPhysicalDeviceMemoryProperties(p.phys, &mp);
  ShareExports ex;
  for (int i = 0; i < kShareSlots; ++i) {
    VkExternalMemoryImageCreateInfo emici{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
    emici.handleTypes = kShareMemHandle;
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.pNext = &emici;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent = {w, h, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (p.CreateImage(p.dev, &ici, nullptr, &p.img[i]) != VK_SUCCESS) return false;
    VkMemoryRequirements mr;
    p.GetImageMemoryRequirements(p.dev, p.img[i], &mr);
    uint32_t type = UINT32_MAX;
    for (uint32_t t = 0; t < mp.memoryTypeCount; ++t) {
      if ((mr.memoryTypeBits & (1u << t)) &&
          (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
        type = t;
        break;
      }
    }
    if (type == UINT32_MAX) return false;
    VkMemoryDedicatedAllocateInfo mdai{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    mdai.image = p.img[i];
    VkExportMemoryAllocateInfo emai{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
    emai.pNext = &mdai;
    emai.handleTypes = kShareMemHandle;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.pNext = &emai;
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = type;
    if (p.AllocateMemory(p.dev, &mai, nullptr, &p.mem[i]) != VK_SUCCESS) return false;
    if (p.BindImageMemory(p.dev, p.img[i], p.mem[i], 0) != VK_SUCCESS) return false;
#if defined(_WIN32)
    VkMemoryGetWin32HandleInfoKHR mghi{VK_STRUCTURE_TYPE_MEMORY_GET_WIN32_HANDLE_INFO_KHR};
    mghi.memory = p.mem[i];
    mghi.handleType = kShareMemHandle;
    if (p.GetMemoryWin32HandleKHR(p.dev, &mghi, &ex.mem_handle[i]) != VK_SUCCESS) return false;
#else
    VkMemoryGetFdInfoKHR mgfi{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
    mgfi.memory = p.mem[i];
    mgfi.handleType = kShareMemHandle;
    if (p.GetMemoryFdKHR(p.dev, &mgfi, &ex.mem_handle[i]) != VK_SUCCESS) return false;
#endif
    ex.mem_size[i] = mr.size;
  }
  p.width = w;
  p.height = h;
  p.format = fmt;
  ++p.generation;
  std::lock_guard<std::mutex> lock(g_share_mutex);
  ex.sem_handle = g_share_exports.sem_handle;
  ex.width = w;
  ex.height = h;
  ex.format = fmt;
  ex.generation = p.generation;
  ex.ready = true;
  g_share_exports = ex;
  REXLOG_INFO("GEVR share: {}x{} shared images (format {})", w, h, int(fmt));
  return true;
}

// ------------------------------------------------------------ depth probe --
// Measures the distance to the surface under the crosshair from the stereo
// pair itself. Each eye's frame copies a thin strip around the crosshair to
// host memory; once both eyes of a frame have landed, the left eye's centre
// patch is block-matched along the right eye's strip. With the clip-space eye
// offset, a point at view depth z (game units) is shifted by +/- s*P00/z in
// NDC (s = half eye separation), so the NDC disparity is d = 2*s*P00/z and
// z_m = z / world_scale = ipd_m * P00 / d: the world scale cancels.
namespace depth {
constexpr int kHalfTemplate = 32;   // template: 64 px wide, centred on the crosshair
constexpr int kMaxDisparity = 320;  // px; about 0.13 m at 2560 px wide, 95 deg
constexpr int kStripW = 2 * kHalfTemplate + kMaxDisparity;
constexpr int kStripH = 16;
constexpr VkDeviceSize kBufBytes = VkDeviceSize(kStripW) * kStripH * 4;

struct Strip {
  bool valid = false;
  int x0 = 0, y0 = 0, w = 0, h = 0;  // copied rect in the output image
  int cx = 0;                        // crosshair column in the output image
  int img_w = 0;
  VkFormat format = VK_FORMAT_UNDEFINED;
  int slot = -1;                     // producer slot whose fence covers the copy
};
struct Pair {
  Strip eye[2];
  uint64_t id = 0;
  bool processed = true;
};

VkBuffer g_buf[2][2] = {};  // [pair parity][eye]
void* g_ptr[2][2] = {};
bool g_ready = false, g_failed = false;
Pair g_pairs[2];
uint64_t g_pair_id = 0;

// Result, read by the VR thread. Metres along the view axis; <= 0 = unknown.
std::atomic<float> g_depth_m{0.f};
std::atomic<int64_t> g_depth_time_ms{0};

bool Init(Producer& p) {
  VkPhysicalDeviceMemoryProperties mp;
  p.GetPhysicalDeviceMemoryProperties(p.phys, &mp);
  for (int i = 0; i < 2; ++i) {
    for (int e = 0; e < 2; ++e) {
      VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
      bci.size = kBufBytes;
      bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
      bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
      if (p.CreateBuffer(p.dev, &bci, nullptr, &g_buf[i][e]) != VK_SUCCESS) return false;
      VkMemoryRequirements mr;
      p.GetBufferMemoryRequirements(p.dev, g_buf[i][e], &mr);
      const VkMemoryPropertyFlags want =
          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
      uint32_t type = UINT32_MAX;
      for (uint32_t t = 0; t < mp.memoryTypeCount; ++t) {
        if ((mr.memoryTypeBits & (1u << t)) && (mp.memoryTypes[t].propertyFlags & want) == want) {
          type = t;
          break;
        }
      }
      if (type == UINT32_MAX) return false;
      VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      mai.allocationSize = mr.size;
      mai.memoryTypeIndex = type;
      VkDeviceMemory mem;
      if (p.AllocateMemory(p.dev, &mai, nullptr, &mem) != VK_SUCCESS) return false;
      if (p.BindBufferMemory(p.dev, g_buf[i][e], mem, 0) != VK_SUCCESS) return false;
      if (p.MapMemory(p.dev, mem, 0, VK_WHOLE_SIZE, 0, &g_ptr[i][e]) != VK_SUCCESS) return false;
    }
  }
  g_ready = true;
  return true;
}

// Luminance-ish value of one texel (format of the guest output image).
inline float Texel(const uint8_t* px, VkFormat fmt) {
  uint32_t v;
  std::memcpy(&v, px, 4);
  switch (fmt) {
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
      return float((v & 0x3FF) + ((v >> 10) & 0x3FF) * 2 + ((v >> 20) & 0x3FF)) * 0.25f;
    default:
      return float((v & 0xFF) + ((v >> 8) & 0xFF) * 2 + ((v >> 16) & 0xFF)) * 1.0f;
  }
}

float StereoP00();

// Block-match one completed pair; updates g_depth_m.
void Process(const Pair& pr, int parity) {
  const Strip& L = pr.eye[0];
  const Strip& R = pr.eye[1];
  if (!L.valid || !R.valid || L.x0 != R.x0 || L.y0 != R.y0 || L.w != R.w || L.h != R.h) return;
  const int w = L.w, h = L.h;
  const auto* lp = static_cast<const uint8_t*>(g_ptr[parity][0]);
  const auto* rp = static_cast<const uint8_t*>(g_ptr[parity][1]);
  static thread_local std::vector<float> lum_l, lum_r;
  lum_l.resize(size_t(w) * h);
  lum_r.resize(size_t(w) * h);
  for (int i = 0; i < w * h; ++i) {
    lum_l[i] = Texel(lp + i * 4, L.format);
    lum_r[i] = Texel(rp + i * 4, R.format);
  }
  // Template columns in strip coordinates.
  const int t0 = std::max(0, L.cx - kHalfTemplate - L.x0);
  const int t1 = std::min(w, L.cx + kHalfTemplate - L.x0);
  if (t1 - t0 < kHalfTemplate) return;
  const int max_d = std::min(kMaxDisparity, t0);  // R[x - d] must stay inside the strip
  // Template mean and contrast: flat regions (sky, fog) can't be matched.
  double mean_l = 0;
  for (int y = 0; y < h; ++y)
    for (int x = t0; x < t1; ++x) mean_l += lum_l[y * w + x];
  const int n = h * (t1 - t0);
  mean_l /= n;
  double var_l = 0;
  for (int y = 0; y < h; ++y)
    for (int x = t0; x < t1; ++x) {
      const double dv = lum_l[y * w + x] - mean_l;
      var_l += dv * dv;
    }
  const double sd_l = std::sqrt(var_l / n);
  const double scale = (L.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
                        L.format == VK_FORMAT_A2R10G10B10_UNORM_PACK32)
                           ? 1023.0
                           : 255.0;
  if (sd_l < 0.02 * scale) return;  // too flat
  // Zero-mean SAD over disparities 0..max_d.
  static thread_local std::vector<double> cost;
  cost.assign(size_t(max_d) + 1, 0.0);
  for (int d = 0; d <= max_d; ++d) {
    double mean_r = 0;
    for (int y = 0; y < h; ++y)
      for (int x = t0; x < t1; ++x) mean_r += lum_r[y * w + x - d];
    mean_r /= n;
    double sad = 0;
    for (int y = 0; y < h; ++y)
      for (int x = t0; x < t1; ++x)
        sad += std::fabs((lum_l[y * w + x] - mean_l) - (lum_r[y * w + x - d] - mean_r));
    cost[d] = sad / n;
  }
  int best = 0;
  for (int d = 1; d <= max_d; ++d)
    if (cost[d] < cost[best]) best = d;
  // Confidence: the best match must clearly beat the typical one.
  std::vector<double> sorted(cost.begin(), cost.end());
  std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
  const double median = sorted[sorted.size() / 2];
  const bool confident = cost[best] < 0.6 * median;
  double sub = best;
  if (best > 0 && best < max_d) {
    const double c0 = cost[best - 1], c1 = cost[best], c2 = cost[best + 1];
    const double den = c0 - 2 * c1 + c2;
    if (den > 1e-9) sub = best + 0.5 * (c0 - c2) / den;
  }
  // Disparity in NDC; z_m = ipd_m * P00 / d_ndc.
  const double d_ndc = 2.0 * sub / double(L.img_w);
  const double ipd_m = REXCVAR_GET(ge_vr_ipd_mm) * 0.001;
  const double p00 = StereoP00();
  double z_m = d_ndc > 1e-5 ? ipd_m * p00 / d_ndc : 1000.0;  // 0 disparity: far away
  z_m = std::clamp(z_m, 0.15, 1000.0);
  static int log_count = 0;
  if (REXCVAR_GET(ge_vr_debug_log) && ++log_count % 30 == 0) {
    REXLOG_INFO("GEVRDEPTH disparity {:.2f} px -> {:.2f} m (best cost {:.1f}, median {:.1f}, "
                "contrast {:.1f}, {})",
                sub, z_m, cost[best], median, sd_l, confident ? "ok" : "rejected");
  }
  if (!confident) return;
  // Smooth in disparity (inverse depth): steady at range, quick up close.
  const float prev = g_depth_m.load(std::memory_order_relaxed);
  const double inv_prev = prev > 0 ? 1.0 / prev : 1.0 / z_m;
  const double inv = inv_prev + 0.35 * (1.0 / z_m - inv_prev);
  g_depth_m.store(float(1.0 / inv), std::memory_order_relaxed);
  g_depth_time_ms.store(std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count(),
                        std::memory_order_relaxed);
}

// Called by the producer while the guest output image is in TRANSFER_SRC
// layout: records the strip copy for this frame's eye.
void Record(Producer& p, VkCommandBuffer cb, VkImage image, VkFormat format, uint32_t width,
            uint32_t height, int eye, const RenderState& st, int slot) {
  if (g_failed || eye < 0 || !REXCVAR_GET(ge_vr_reticle_auto_depth)) return;
  if (!g_ready && !Init(p)) {
    REXLOG_WARN("GEVR depth probe: init failed; reticle stays at a fixed distance");
    g_failed = true;
    return;
  }
  if (eye == 0) {
    // New pair. Before reusing the older pair's buffers, finish it.
    const int parity = int((g_pair_id + 1) & 1);
    Pair& old = g_pairs[parity];
    if (!old.processed && old.eye[1].valid) {
      for (int e = 0; e < 2; ++e) {
        const int s = old.eye[e].slot;
        if (s >= 0 && p.fence_pending[s]) p.WaitForFences(p.dev, 1, &p.fence[s], VK_TRUE, UINT64_MAX);
      }
      Process(old, parity);
    }
    ++g_pair_id;
    g_pairs[g_pair_id & 1] = Pair{};
    g_pairs[g_pair_id & 1].id = g_pair_id;
    g_pairs[g_pair_id & 1].processed = false;
  }
  const int parity = int(g_pair_id & 1);
  Pair& pr = g_pairs[parity];
  // Crosshair in pixels (NDC, +Y down); screen centre when there is none.
  const float cxn = st.crosshair ? st.cx : 0.f, cyn = st.crosshair ? st.cy : 0.f;
  const int px = std::clamp(int((cxn * 0.5f + 0.5f) * float(width)), 0, int(width) - 1);
  const int py = std::clamp(int((cyn * 0.5f + 0.5f) * float(height)), 0, int(height) - 1);
  Strip strip;
  strip.x0 = std::clamp(px - kHalfTemplate - kMaxDisparity, 0, int(width) - 1);
  const int x1 = std::clamp(px + kHalfTemplate, strip.x0 + 1, int(width));
  strip.w = x1 - strip.x0;
  strip.y0 = std::clamp(py - kStripH / 2, 0, std::max(0, int(height) - kStripH));
  strip.h = std::min(kStripH, int(height));
  strip.cx = px;
  strip.img_w = int(width);
  strip.format = format;
  strip.slot = slot;
  if (eye == 1) {
    // Use the left eye's rect so the strips line up.
    const Strip& l = pr.eye[0];
    if (!l.valid) return;
    strip.x0 = l.x0; strip.y0 = l.y0; strip.w = l.w; strip.h = l.h; strip.cx = l.cx;
  }
  VkBufferImageCopy c{};
  c.bufferOffset = 0;
  c.bufferRowLength = uint32_t(strip.w);
  c.bufferImageHeight = uint32_t(strip.h);
  c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  c.imageOffset = {strip.x0, strip.y0, 0};
  c.imageExtent = {uint32_t(strip.w), uint32_t(strip.h), 1};
  p.CmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_buf[parity][eye], 1, &c);
  strip.valid = true;
  pr.eye[eye] = strip;
}
}  // namespace depth

void OnGuestOutputRefreshed(const rex::ui::vulkan::VulkanDevice* device, VkImage image,
                            VkFormat src_format, VkImageLayout layout, VkPipelineStageFlags stage,
                            VkAccessFlags access, uint32_t width, uint32_t height) {
  if (g_share_failed.load(std::memory_order_relaxed)) return;
  Producer& p = g_prod;
  if (!p.ready && !ProducerInit(device)) {
    REXLOG_WARN("GEVR share: producer init failed; using CPU capture");
    g_share_failed = true;
    return;
  }
  if ((width != p.width || height != p.height ||
       p.format != static_cast<VkFormat>(g_share_format.load())) &&
      !ProducerCreateImages(width, height)) {
    REXLOG_WARN("GEVR share: creating shared images failed; using CPU capture");
    g_share_failed = true;
    return;
  }
  const uint64_t value = p.value + 1;
  const int slot = static_cast<int>(value % kShareSlots);
  if (p.fence_pending[slot]) {
    p.WaitForFences(p.dev, 1, &p.fence[slot], VK_TRUE, UINT64_MAX);
    p.ResetFences(p.dev, 1, &p.fence[slot]);
    p.fence_pending[slot] = false;
  }
  VkCommandBuffer cb = p.cmd[slot];
  p.ResetCommandBuffer(cb, 0);
  VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  p.BeginCommandBuffer(cb, &bi);
  VkImageMemoryBarrier b[2] = {{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER},
                               {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}};
  const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  b[0].srcAccessMask = access;
  b[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  b[0].oldLayout = layout;
  b[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  b[0].srcQueueFamilyIndex = b[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b[0].image = image;
  b[0].subresourceRange = range;
  b[1].srcAccessMask = 0;
  b[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  b[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  b[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  b[1].srcQueueFamilyIndex = b[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b[1].image = p.img[slot];
  b[1].subresourceRange = range;
  p.CmdPipelineBarrier(cb, stage | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                               VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 2, b);
  VkImageBlit blit{};
  blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  blit.srcOffsets[1] = {int32_t(width), int32_t(height), 1};
  blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  blit.dstOffsets[1] = {int32_t(width), int32_t(height), 1};
  p.CmdBlitImage(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, p.img[slot],
                 VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
  // State of this frame: for the guest swap it is the queue front (popped
  // right after the refresh); for the replayed right eye it is the state
  // popped by the left eye's present.
  const int present_eye = rex::graphics::GetStereoPresentEye();
  RenderState st;
  {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (present_eye == 1) {
      st = g_host_state;
    } else {
      st = g_swap_queue.empty() ? g_tick_state : g_swap_queue.front();
    }
  }
  st.eye = present_eye;
  depth::Record(p, cb, image, src_format, width, height, present_eye, st, slot);
  // Guest output back to how the presenter expects it; shared image handed
  // to the external (VR) device.
  b[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  b[0].dstAccessMask = access;
  b[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  b[0].newLayout = layout;
  b[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  b[1].dstAccessMask = 0;
  b[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  b[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
  b[1].srcQueueFamilyIndex = p.family;
  b[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
  p.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       stage | VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 2,
                       b);
  p.EndCommandBuffer(cb);
  VkTimelineSemaphoreSubmitInfo tssi{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
  tssi.signalSemaphoreValueCount = 1;
  tssi.pSignalSemaphoreValues = &value;
  VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.pNext = &tssi;
  si.commandBufferCount = 1;
  si.pCommandBuffers = &cb;
  si.signalSemaphoreCount = 1;
  si.pSignalSemaphores = &p.timeline;
  VkResult r;
  {
    auto q = p.sdk->AcquireQueue(p.family, 0);
    r = p.QueueSubmit(q.queue(), 1, &si, p.fence[slot]);
  }
  if (r != VK_SUCCESS) {
    REXLOG_WARN("GEVR share: submit failed ({}); using CPU capture", int(r));
    g_share_failed = true;
    return;
  }
  p.fence_pending[slot] = true;
  p.value = value;
  std::lock_guard<std::mutex> lock(g_share_mutex);
  g_share_latest = {value, slot, st, width, height, p.generation};
  if (st.eye == 0 || st.eye == 1) g_share_eye[st.eye] = g_share_latest;
}

size_t QueueDepth() {
  std::lock_guard<std::mutex> lock(g_state_mutex);
  return g_swap_queue.size();
}

std::mutex g_eyeshot_mutex;
int g_eyeshot_eye = -2;  // -2 = no request
std::string g_eyeshot_path;
std::string g_eyeshot_pair_right;  // if set: after the left shot, take the next right one

// Clip-space X offset for the eye being drawn (SDK per-draw hook). Moving the
// eye by d along the camera's right axis maps to x_clip -= d * P00, with
// P00 = 1 / tan(horizontal half-FOV).
namespace depth {
// Horizontal projection scale of the game camera: 1 / tan(horizontal half-FOV).
float StereoP00() {
  const float half_v = 0.5f * static_cast<float>(REXCVAR_GET(ge_vr_fov)) * 0.017453292519943295f;
  return 1.0f / (std::tan(half_v) * (16.0f / 9.0f));
}
}  // namespace depth

float StereoClipX(int eye) {
  if (eye < 0) return 0.0f;
  const float half_sep = static_cast<float>(0.5 * REXCVAR_GET(ge_vr_ipd_mm) * 0.001 *
                                            REXCVAR_GET(ge_vr_world_scale));
  const float half_v = 0.5f * static_cast<float>(REXCVAR_GET(ge_vr_fov)) * 0.017453292519943295f;
  const float p00 = 1.0f / (std::tan(half_v) * (16.0f / 9.0f));
  // Left eye sits at -half_sep: the scene shifts right (+X); right eye: -X.
  return (eye == 0 ? 1.0f : -1.0f) * half_sep * p00;
}

// Called after each host present. eye 0/-1: a guest swap (pops its state);
// eye 1: the replayed right eye of the same guest frame (reuses that state).
void OnHostSwap(int eye) {
  RenderState st;
  {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (eye != 1 && !g_swap_queue.empty()) {
      g_host_state = g_swap_queue.front();
      g_swap_queue.pop_front();
    }
    g_host_state.eye = eye;
    st = g_host_state;
  }
  g_host_seq.fetch_add(1, std::memory_order_release);
  // Debug eye capture: the guest output now holds exactly this swap's frame.
  std::string path;
  {
    std::lock_guard<std::mutex> lock(g_eyeshot_mutex);
    if (g_eyeshot_eye == -2 || g_eyeshot_eye != st.eye) return;
    path = g_eyeshot_path;
    if (st.eye == 0 && !g_eyeshot_pair_right.empty()) {
      // Pair: the right eye of the same tick is the very next swap.
      g_eyeshot_eye = 1;
      g_eyeshot_path = g_eyeshot_pair_right;
      g_eyeshot_pair_right.clear();
    } else {
      g_eyeshot_eye = -2;
    }
  }
  auto* ks = rex::system::kernel_state();
  auto* rt = ks ? ks->emulator() : nullptr;
  auto* gs = rt ? static_cast<rex::graphics::GraphicsSystem*>(rt->graphics_system()) : nullptr;
  auto* pr = gs ? gs->presenter() : nullptr;
  rex::ui::RawImage img;
  if (!pr || !pr->CaptureGuestOutput(img) || !img.width) {
    REXLOG_INFO("GEVR eyeshot eye={} FAILED", st.eye);
    return;
  }
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return;
  std::fprintf(f, "P6\n%u %u\n255\n", img.width, img.height);
  for (uint32_t y = 0; y < img.height; ++y) {
    const uint8_t* row = img.data.data() + size_t(y) * img.stride;
    for (uint32_t x = 0; x < img.width; ++x) std::fwrite(row + x * 4, 1, 3, f);
  }
  std::fclose(f);
  REXLOG_INFO("GEVR eyeshot eye={} -> {}", st.eye, path);
}

void QuatToYawPitchRoll(const XrQuaternionf& q, float& yaw, float& pitch, float& roll) {
  constexpr float kRad2Deg = 57.29577951308232f;
  const float x = q.x, y = q.y, z = q.z, w = q.w;
  yaw = std::atan2(2.f * (w * y + x * z), 1.f - 2.f * (x * x + y * y)) * kRad2Deg;
  float sp = 2.f * (w * x - y * z);
  sp = std::fmax(-1.f, std::fmin(1.f, sp));
  pitch = std::asin(sp) * kRad2Deg;
  roll = std::atan2(2.f * (w * z + x * y), 1.f - 2.f * (x * x + z * z)) * kRad2Deg;
}

XrQuaternionf YawPitchToQuat(float yaw_deg, float pitch_deg) {
  constexpr float kDeg2Rad = 0.017453292519943295f;
  const float hy = yaw_deg * kDeg2Rad * 0.5f, hp = pitch_deg * kDeg2Rad * 0.5f;
  // q = qYaw(about +Y) * qPitch(about +X)
  const float cy = std::cos(hy), sy = std::sin(hy), cp = std::cos(hp), sp = std::sin(hp);
  return XrQuaternionf{cy * sp, sy * cp, -sy * sp, cy * cp};
}


// --- Vulkan entry points, loaded at runtime from the Vulkan loader ------------
// The SDK builds with its own Vulkan loading setup, so this module resolves
// everything it uses itself instead of relying on linked prototypes.
#define GE_VK_FUNCS(X)                       \
  X(vkEnumerateDeviceExtensionProperties)    \
  X(vkGetPhysicalDeviceMemoryProperties)     \
  X(vkGetPhysicalDeviceQueueFamilyProperties) \
  X(vkGetDeviceProcAddr)                     \
  X(vkDestroyInstance)
#define GE_VK_DEVICE_FUNCS(X)  \
  X(vkGetDeviceQueue)          \
  X(vkCreateCommandPool)       \
  X(vkAllocateCommandBuffers)  \
  X(vkCreateBuffer)            \
  X(vkGetBufferMemoryRequirements) \
  X(vkAllocateMemory)          \
  X(vkBindBufferMemory)        \
  X(vkMapMemory)               \
  X(vkBeginCommandBuffer)      \
  X(vkEndCommandBuffer)        \
  X(vkResetCommandBuffer)      \
  X(vkCmdPipelineBarrier)      \
  X(vkCmdCopyBufferToImage)    \
  X(vkQueueSubmit)             \
  X(vkCreateFence)             \
  X(vkWaitForFences)           \
  X(vkResetFences)             \
  X(vkDeviceWaitIdle)          \
  X(vkDestroyDevice)
#define GE_DECL(name) PFN_##name name##_ = nullptr;
GE_VK_FUNCS(GE_DECL)
GE_VK_DEVICE_FUNCS(GE_DECL)
#undef GE_DECL

bool LoadVulkanLoader() {
#if defined(_WIN32)
  HMODULE lib = LoadLibraryA("vulkan-1.dll");
  if (!lib) return false;
  vkGetInstanceProcAddr_ = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
      reinterpret_cast<void*>(GetProcAddress(lib, "vkGetInstanceProcAddr")));
#else
  void* lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
  if (!lib) return false;
  vkGetInstanceProcAddr_ =
      reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
#endif
  return vkGetInstanceProcAddr_ != nullptr;
}

#define XR_CHECK(expr)                                                       \
  do {                                                                       \
    XrResult r_ = (expr);                                                    \
    if (XR_FAILED(r_)) {                                                     \
      REXLOG_ERROR("GEVR {} failed: {}", #expr, static_cast<int>(r_));       \
      return false;                                                          \
    }                                                                        \
  } while (0)

struct Swapchain {
  XrSwapchain handle = XR_NULL_HANDLE;
  uint32_t width = 0, height = 0;
  std::vector<XrSwapchainImageVulkan2KHR> images;
};

class VrOutput {
 public:
  // Returns false if the session could not be set up (no runtime, headset
  // not connected...); true once a session ran and ended.
  bool Run(bool log_failure) {
    if (!LoadVulkanLoader()) {
      if (log_failure) REXLOG_ERROR("GEVR: Vulkan loader not found");
      return false;
    }
    if (!InitXr() || !InitVulkan() || !InitSession()) {
      if (log_failure) {
        REXLOG_WARN("GEVR: VR session setup failed (no OpenXR runtime or headset?); retrying");
      }
      Teardown();
      return false;
    }
    REXLOG_INFO("GEVR: OpenXR session created ({})", runtime_name_);
    capture_thread_ = std::thread([this] { CaptureLoop(); });
    Loop();
    stop_capture_ = true;
    capture_thread_.join();
    Teardown();
    return true;
  }

  // Release the session, the OpenXR instance and this thread's Vulkan device
  // so a new VrOutput can start from scratch (headset reconnects, runtime
  // restarts, ge_vr_restart).
  void Teardown() {
    if (device_ && vkDeviceWaitIdle_) vkDeviceWaitIdle_(device_);
    if (session_ != XR_NULL_HANDLE) xrDestroySession(session_);  // also its swapchains/spaces
    session_ = XR_NULL_HANDLE;
    if (instance_ != XR_NULL_HANDLE) xrDestroyInstance(instance_);
    instance_ = XR_NULL_HANDLE;
    if (device_ && vkDestroyDevice_) vkDestroyDevice_(device_, nullptr);
    device_ = VK_NULL_HANDLE;
    if (vk_instance_ && vkDestroyInstance_) vkDestroyInstance_(vk_instance_, nullptr);
    vk_instance_ = VK_NULL_HANDLE;
    g_active.store(false, std::memory_order_relaxed);
    REXLOG_INFO("GEVR: session torn down");
  }

 private:
  // ---------------------------------------------------------------- OpenXR --
  bool InitXr() {
    // XR_EXT_user_presence (if offered) tells us when the headset is put back
    // on, so a session the runtime left unfocused after sleep can be rebuilt.
    {
      uint32_t n = 0;
      xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr);
      std::vector<XrExtensionProperties> props(n, {XR_TYPE_EXTENSION_PROPERTIES});
      xrEnumerateInstanceExtensionProperties(nullptr, n, &n, props.data());
      for (const auto& e : props) {
        if (std::strcmp(e.extensionName, XR_EXT_USER_PRESENCE_EXTENSION_NAME) == 0) {
          has_presence_ext_ = true;
        }
      }
    }
    const char* exts[] = {XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME, XR_EXT_USER_PRESENCE_EXTENSION_NAME};
    XrInstanceCreateInfo ici{XR_TYPE_INSTANCE_CREATE_INFO};
    std::strncpy(ici.applicationInfo.applicationName, "GoldenEye Recomp VR",
                 XR_MAX_APPLICATION_NAME_SIZE - 1);
    ici.applicationInfo.applicationVersion = 1;
    std::strncpy(ici.applicationInfo.engineName, "rexglue", XR_MAX_ENGINE_NAME_SIZE - 1);
    ici.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    ici.enabledExtensionCount = has_presence_ext_ ? 2 : 1;
    ici.enabledExtensionNames = exts;
    XR_CHECK(xrCreateInstance(&ici, &instance_));

    XrInstanceProperties props{XR_TYPE_INSTANCE_PROPERTIES};
    if (XR_SUCCEEDED(xrGetInstanceProperties(instance_, &props))) {
      runtime_name_ = props.runtimeName;
    }

    XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO};
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XR_CHECK(xrGetSystem(instance_, &sgi, &system_));

    auto get = [&](const char* name, PFN_xrVoidFunction* out) {
      return XR_SUCCEEDED(xrGetInstanceProcAddr(instance_, name, out));
    };
    if (!get("xrGetVulkanGraphicsRequirements2KHR",
             reinterpret_cast<PFN_xrVoidFunction*>(&xrGetVulkanGraphicsRequirements2KHR_)) ||
        !get("xrCreateVulkanInstanceKHR",
             reinterpret_cast<PFN_xrVoidFunction*>(&xrCreateVulkanInstanceKHR_)) ||
        !get("xrGetVulkanGraphicsDevice2KHR",
             reinterpret_cast<PFN_xrVoidFunction*>(&xrGetVulkanGraphicsDevice2KHR_)) ||
        !get("xrCreateVulkanDeviceKHR",
             reinterpret_cast<PFN_xrVoidFunction*>(&xrCreateVulkanDeviceKHR_))) {
      REXLOG_ERROR("GEVR: runtime lacks XR_KHR_vulkan_enable2 functions");
      return false;
    }
    XrGraphicsRequirementsVulkan2KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN2_KHR};
    XR_CHECK(xrGetVulkanGraphicsRequirements2KHR_(instance_, system_, &req));
    return true;
  }

  // ---------------------------------------------------------------- Vulkan --
  bool InitVulkan() {
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "GoldenEye Recomp VR";
    app.apiVersion = VK_API_VERSION_1_2;
    VkInstanceCreateInfo vici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    vici.pApplicationInfo = &app;

    XrVulkanInstanceCreateInfoKHR xvici{XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR};
    xvici.systemId = system_;
    xvici.pfnGetInstanceProcAddr = vkGetInstanceProcAddr_;
    xvici.vulkanCreateInfo = &vici;
    VkResult vr = VK_SUCCESS;
    XR_CHECK(xrCreateVulkanInstanceKHR_(instance_, &xvici, &vk_instance_, &vr));
    if (vr != VK_SUCCESS) {
      REXLOG_ERROR("GEVR: vkCreateInstance failed: {}", static_cast<int>(vr));
      return false;
    }
#define GE_LOAD(name)                                                              \
  name##_ = reinterpret_cast<PFN_##name>(vkGetInstanceProcAddr_(vk_instance_, #name)); \
  if (!name##_) {                                                                  \
    REXLOG_ERROR("GEVR: missing {}", #name);                                       \
    return false;                                                                  \
  }
    GE_VK_FUNCS(GE_LOAD)

    XrVulkanGraphicsDeviceGetInfoKHR gdi{XR_TYPE_VULKAN_GRAPHICS_DEVICE_GET_INFO_KHR};
    gdi.systemId = system_;
    gdi.vulkanInstance = vk_instance_;
    XR_CHECK(xrGetVulkanGraphicsDevice2KHR_(instance_, &gdi, &phys_));

    uint32_t qf_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties_(phys_, &qf_count, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qf_count);
    vkGetPhysicalDeviceQueueFamilyProperties_(phys_, &qf_count, qfs.data());
    queue_family_ = UINT32_MAX;
    for (uint32_t i = 0; i < qf_count; ++i) {
      if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
        queue_family_ = i;
        break;
      }
    }
    if (queue_family_ == UINT32_MAX) return false;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queue_family_;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    // GPU frame sharing with the game's device needs external memory and
    // semaphores (Win32 handles or fds) plus timeline semaphores.
    const char* share_exts[] = {kShareMemExt, kShareSemExt};
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    {
      uint32_t n = 0;
      vkEnumerateDeviceExtensionProperties_(phys_, nullptr, &n, nullptr);
      std::vector<VkExtensionProperties> exts(n);
      vkEnumerateDeviceExtensionProperties_(phys_, nullptr, &n, exts.data());
      int found = 0;
      for (const auto& e : exts) {
        for (const char* want : share_exts) found += std::strcmp(e.extensionName, want) == 0;
      }
      share_supported_ = found == 2;
    }
    if (share_supported_) {
      dci.enabledExtensionCount = 2;
      dci.ppEnabledExtensionNames = share_exts;
      f12.timelineSemaphore = VK_TRUE;
      dci.pNext = &f12;
    }
    XrVulkanDeviceCreateInfoKHR xdci{XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR};
    xdci.systemId = system_;
    xdci.pfnGetInstanceProcAddr = vkGetInstanceProcAddr_;
    xdci.vulkanPhysicalDevice = phys_;
    xdci.vulkanCreateInfo = &dci;
    XR_CHECK(xrCreateVulkanDeviceKHR_(instance_, &xdci, &device_, &vr));
    if (vr != VK_SUCCESS) {
      REXLOG_ERROR("GEVR: vkCreateDevice failed: {}", static_cast<int>(vr));
      return false;
    }
#define GE_LOAD_DEV(name)                                                          \
  name##_ = reinterpret_cast<PFN_##name>(vkGetDeviceProcAddr_(device_, #name));    \
  if (!name##_) {                                                                  \
    REXLOG_ERROR("GEVR: missing {}", #name);                                       \
    return false;                                                                  \
  }
    GE_VK_DEVICE_FUNCS(GE_LOAD_DEV)
    vkGetDeviceQueue_(device_, queue_family_, 0, &queue_);
    if (share_supported_) {
#define GE_C(name) c_##name = reinterpret_cast<PFN_vk##name>(vkGetDeviceProcAddr_(device_, "vk" #name)); \
  share_supported_ = share_supported_ && c_##name;
      GE_C(CreateImage) GE_C(GetImageMemoryRequirements) GE_C(BindImageMemory)
      GE_C(CreateSemaphore) GE_C(CmdCopyImage)
#undef GE_C
#if defined(_WIN32)
      c_ImportSemaphoreShare = reinterpret_cast<PFN_vkImportSemaphoreWin32HandleKHR>(
          vkGetDeviceProcAddr_(device_, "vkImportSemaphoreWin32HandleKHR"));
#else
      c_ImportSemaphoreShare = reinterpret_cast<PFN_vkImportSemaphoreFdKHR>(
          vkGetDeviceProcAddr_(device_, "vkImportSemaphoreFdKHR"));
#endif
      share_supported_ = share_supported_ && c_ImportSemaphoreShare;
    }

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = queue_family_;
    if (vkCreateCommandPool_(device_, &cpci, nullptr, &cmd_pool_) != VK_SUCCESS) return false;
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = cmd_pool_;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    if (vkAllocateCommandBuffers_(device_, &cbai, &cmd_) != VK_SUCCESS) return false;
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    if (vkCreateFence_(device_, &fci, nullptr, &fence_) != VK_SUCCESS) return false;
    return true;
  }

  bool EnsureStaging(VkDeviceSize size) {
    if (staging_size_ >= size) return true;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (vkCreateBuffer_(device_, &bci, nullptr, &staging_) != VK_SUCCESS) return false;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements_(device_, staging_, &mr);
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties_(phys_, &mp);
    uint32_t type = UINT32_MAX;
    const VkMemoryPropertyFlags want =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
      if ((mr.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) {
        type = i;
        break;
      }
    }
    if (type == UINT32_MAX) return false;
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = type;
    if (vkAllocateMemory_(device_, &mai, nullptr, &staging_mem_) != VK_SUCCESS) return false;
    vkBindBufferMemory_(device_, staging_, staging_mem_, 0);
    vkMapMemory_(device_, staging_mem_, 0, VK_WHOLE_SIZE, 0, &staging_ptr_);
    staging_size_ = size;
    return true;
  }

  // --------------------------------------------------------------- Session --
  bool InitSession() {
    XrGraphicsBindingVulkan2KHR binding{XR_TYPE_GRAPHICS_BINDING_VULKAN2_KHR};
    binding.instance = vk_instance_;
    binding.physicalDevice = phys_;
    binding.device = device_;
    binding.queueFamilyIndex = queue_family_;
    binding.queueIndex = 0;
    XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &binding;
    sci.systemId = system_;
    XR_CHECK(xrCreateSession(instance_, &sci, &session_));

    XrReferenceSpaceCreateInfo rsci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rsci.poseInReferenceSpace.orientation.w = 1.0f;
    XR_CHECK(xrCreateReferenceSpace(session_, &rsci, &local_space_));
    if (!InitActions()) {
      REXLOG_WARN("GEVR: controller input unavailable");
    }

    uint32_t n = 0;
    XR_CHECK(xrEnumerateSwapchainFormats(session_, 0, &n, nullptr));
    std::vector<int64_t> formats(n);
    XR_CHECK(xrEnumerateSwapchainFormats(session_, n, &n, formats.data()));
    // The guest image is sRGB-encoded 8-bit; an _SRGB swapchain makes the
    // compositor decode it correctly.
    for (int64_t want : {int64_t(VK_FORMAT_R8G8B8A8_SRGB), int64_t(VK_FORMAT_B8G8R8A8_SRGB)}) {
      for (int64_t f : formats) {
        if (f == want) {
          swap_format_ = want;
          break;
        }
      }
      if (swap_format_) break;
    }
    if (!swap_format_) {
      REXLOG_ERROR("GEVR: runtime offers no 8-bit sRGB swapchain format");
      return false;
    }
    g_share_format = swap_format_ == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM
                                                              : VK_FORMAT_R8G8B8A8_UNORM;
    if (share_supported_ && rex::ui::vulkan::IsExternalImageSharingSupported()) {
      rex::ui::vulkan::SetGuestOutputRefreshedCallback(&OnGuestOutputRefreshed);
      REXLOG_INFO("GEVR: GPU frame sharing enabled");
    } else {
      REXLOG_INFO("GEVR: GPU frame sharing unavailable (vr={}, game={}); using CPU capture",
                  share_supported_, rex::ui::vulkan::IsExternalImageSharingSupported());
    }
    return true;
  }

  // ----------------------------------------------------------- Controllers --
  XrPath Path(const char* str) {
    XrPath p = XR_NULL_PATH;
    xrStringToPath(instance_, str, &p);
    return p;
  }

  bool MakeAction(XrActionType type, const char* name, const char* label, XrAction* out,
                  bool both_hands = false) {
    XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
    ci.actionType = type;
    std::strncpy(ci.actionName, name, XR_MAX_ACTION_NAME_SIZE - 1);
    std::strncpy(ci.localizedActionName, label, XR_MAX_LOCALIZED_ACTION_NAME_SIZE - 1);
    if (both_hands) {
      ci.countSubactionPaths = 2;
      ci.subactionPaths = hand_paths_;
    }
    return XR_SUCCEEDED(xrCreateAction(action_set_, &ci, out));
  }

  bool InitActions() {
    XrActionSetCreateInfo asci{XR_TYPE_ACTION_SET_CREATE_INFO};
    std::strncpy(asci.actionSetName, "gameplay", XR_MAX_ACTION_SET_NAME_SIZE - 1);
    std::strncpy(asci.localizedActionSetName, "Gameplay", XR_MAX_LOCALIZED_ACTION_SET_NAME_SIZE - 1);
    XR_CHECK(xrCreateActionSet(instance_, &asci, &action_set_));
    hand_paths_[0] = Path("/user/hand/left");
    hand_paths_[1] = Path("/user/hand/right");

    bool ok = MakeAction(XR_ACTION_TYPE_VECTOR2F_INPUT, "move", "Move", &a_move_) &&
              MakeAction(XR_ACTION_TYPE_VECTOR2F_INPUT, "turn", "Turn", &a_turn_) &&
              MakeAction(XR_ACTION_TYPE_FLOAT_INPUT, "fire", "Fire", &a_fire_) &&
              MakeAction(XR_ACTION_TYPE_FLOAT_INPUT, "aim", "Aim", &a_aim_) &&
              MakeAction(XR_ACTION_TYPE_BOOLEAN_INPUT, "btn_a", "A", &a_a_) &&
              MakeAction(XR_ACTION_TYPE_BOOLEAN_INPUT, "btn_b", "B", &a_b_) &&
              MakeAction(XR_ACTION_TYPE_BOOLEAN_INPUT, "btn_x", "X", &a_x_) &&
              MakeAction(XR_ACTION_TYPE_BOOLEAN_INPUT, "btn_y", "Y", &a_y_) &&
              MakeAction(XR_ACTION_TYPE_FLOAT_INPUT, "grip_l", "Left grip", &a_grip_l_) &&
              MakeAction(XR_ACTION_TYPE_FLOAT_INPUT, "grip_r", "Right grip", &a_grip_r_) &&
              MakeAction(XR_ACTION_TYPE_BOOLEAN_INPUT, "click_l", "Left stick click", &a_click_l_) &&
              MakeAction(XR_ACTION_TYPE_BOOLEAN_INPUT, "click_r", "Right stick click", &a_click_r_) &&
              MakeAction(XR_ACTION_TYPE_BOOLEAN_INPUT, "menu", "Watch", &a_menu_) &&
              MakeAction(XR_ACTION_TYPE_POSE_INPUT, "hand_aim", "Hand aim", &a_hand_aim_, true);
    if (!ok) return false;

    const std::pair<XrAction, const char*> binds[] = {
        {a_move_, "/user/hand/left/input/thumbstick"},
        {a_turn_, "/user/hand/right/input/thumbstick"},
        {a_fire_, "/user/hand/right/input/trigger/value"},
        {a_aim_, "/user/hand/left/input/trigger/value"},
        {a_a_, "/user/hand/right/input/a/click"},
        {a_b_, "/user/hand/right/input/b/click"},
        {a_x_, "/user/hand/left/input/x/click"},
        {a_y_, "/user/hand/left/input/y/click"},
        {a_grip_l_, "/user/hand/left/input/squeeze/value"},
        {a_grip_r_, "/user/hand/right/input/squeeze/value"},
        {a_click_l_, "/user/hand/left/input/thumbstick/click"},
        {a_click_r_, "/user/hand/right/input/thumbstick/click"},
        {a_hand_aim_, "/user/hand/left/input/aim/pose"},
        {a_hand_aim_, "/user/hand/right/input/aim/pose"},
    };
    std::vector<XrActionSuggestedBinding> sb;
    for (const auto& b : binds) sb.push_back({b.first, Path(b.second)});
    XrInteractionProfileSuggestedBinding ipsb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    ipsb.interactionProfile = Path("/interaction_profiles/oculus/touch_controller");
    ipsb.countSuggestedBindings = static_cast<uint32_t>(sb.size());
    ipsb.suggestedBindings = sb.data();
    XR_CHECK(xrSuggestInteractionProfileBindings(instance_, &ipsb));

    for (int h = 0; h < 2; ++h) {
      XrActionSpaceCreateInfo sci{XR_TYPE_ACTION_SPACE_CREATE_INFO};
      sci.action = a_hand_aim_;
      sci.subactionPath = hand_paths_[h];
      sci.poseInActionSpace.orientation.w = 1.0f;
      XR_CHECK(xrCreateActionSpace(session_, &sci, &hand_space_[h]));
    }
    XrSessionActionSetsAttachInfo ai{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    ai.countActionSets = 1;
    ai.actionSets = &action_set_;
    XR_CHECK(xrAttachSessionActionSets(session_, &ai));
    actions_ready_ = true;
    return true;
  }

  float GetFloat(XrAction a) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    XrActionStateFloat st{XR_TYPE_ACTION_STATE_FLOAT};
    return XR_SUCCEEDED(xrGetActionStateFloat(session_, &gi, &st)) && st.isActive
               ? st.currentState
               : 0.f;
  }
  bool GetBool(XrAction a) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    XrActionStateBoolean st{XR_TYPE_ACTION_STATE_BOOLEAN};
    return XR_SUCCEEDED(xrGetActionStateBoolean(session_, &gi, &st)) && st.isActive &&
           st.currentState;
  }
  XrVector2f GetVec2(XrAction a, bool* active) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    XrActionStateVector2f st{XR_TYPE_ACTION_STATE_VECTOR2F};
    const bool ok = XR_SUCCEEDED(xrGetActionStateVector2f(session_, &gi, &st)) && st.isActive;
    if (active) *active = *active || ok;
    return ok ? st.currentState : XrVector2f{0, 0};
  }

  // Read the controllers and publish them as an Xbox pad.
  void ReadActions() {
    if (!actions_ready_ || state_ != XR_SESSION_STATE_FOCUSED) {
      std::lock_guard<std::mutex> lock(g_state_mutex);
      g_pad.valid = false;
      return;
    }
    XrActiveActionSet active{action_set_, XR_NULL_PATH};
    XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
    si.countActiveActionSets = 1;
    si.activeActionSets = &active;
    if (XR_FAILED(xrSyncActions(session_, &si))) return;

    auto axis = [](float v) {
      v = std::fmax(-1.f, std::fmin(1.f, v));
      return static_cast<int16_t>(v * 32767.f);
    };
    auto trig = [](float v) {
      return static_cast<uint8_t>(std::fmax(0.f, std::fmin(1.f, v)) * 255.f + 0.5f);
    };
    bool any = false;
    const XrVector2f mv = GetVec2(a_move_, &any);
    const XrVector2f tn = GetVec2(a_turn_, &any);
    PadState p;
    p.valid = any;
    p.lx = axis(mv.x);
    p.ly = axis(mv.y);
    p.rx = axis(tn.x);
    p.ry = 0;  // pitch comes from the head
    // Layout chosen by the player (2026-12-04). Pad meanings in this game:
    // A = use/doors, X = reload, Y = next weapon, B = next item,
    // RB = graphics quality.
    //   Quest A -> pad A (doors)       Quest B -> pad X (reload)
    //   Quest X -> pad Y (weapon)      Quest Y -> pad B (item)
    //   right trigger or right grip -> RT (fire)
    //   left grip -> RB (graphics quality toggle)
    p.rt = trig(std::fmax(GetFloat(a_fire_), GetFloat(a_grip_r_)));
    p.lt = trig(GetFloat(a_aim_));
    uint16_t b = 0;
    if (GetBool(a_a_)) b |= 0x1000;                // pad A
    if (GetBool(a_b_)) b |= 0x4000;                // pad X
    if (GetBool(a_x_)) b |= 0x8000;                // pad Y
    if (GetBool(a_y_)) b |= 0x2000;                // pad B
    if (GetFloat(a_grip_l_) > 0.5f) b |= 0x0200;   // pad RB
    // Start (watch) is the left stick click: the left menu button opens the
    // runtime's own menu on Quest, which takes input focus away from the game.
    if (GetBool(a_click_l_)) b |= 0x0010;  // Start
    if (GetBool(a_click_r_)) b |= 0x0080;  // R3
    p.buttons = b;
    std::lock_guard<std::mutex> lock(g_state_mutex);
    g_pad = p;
  }

  // ------------------------------------------------- GPU frame sharing (in) --
  bool ShareActive() const {
    return rex::ui::vulkan::HasGuestOutputRefreshedCallback() && !g_share_failed.load();
  }

  bool ImportShared(const ShareExports& ex) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties_(phys_, &mp);
    for (int i = 0; i < kShareSlots; ++i) {
      VkExternalMemoryImageCreateInfo emici{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
      emici.handleTypes = kShareMemHandle;
      VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      ici.pNext = &emici;
      ici.imageType = VK_IMAGE_TYPE_2D;
      ici.format = ex.format;
      ici.extent = {ex.width, ex.height, 1};
      ici.mipLevels = 1;
      ici.arrayLayers = 1;
      ici.samples = VK_SAMPLE_COUNT_1_BIT;
      ici.tiling = VK_IMAGE_TILING_OPTIMAL;
      ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
      ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
      if (c_CreateImage(device_, &ici, nullptr, &shared_img_[i]) != VK_SUCCESS) return false;
      VkMemoryRequirements mr;
      c_GetImageMemoryRequirements(device_, shared_img_[i], &mr);
      uint32_t type = UINT32_MAX;
      for (uint32_t t = 0; t < mp.memoryTypeCount; ++t) {
        if ((mr.memoryTypeBits & (1u << t)) &&
            (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
          type = t;
          break;
        }
      }
      if (type == UINT32_MAX) return false;
      VkMemoryDedicatedAllocateInfo mdai{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
      mdai.image = shared_img_[i];
#if defined(_WIN32)
      // Importing an opaque Win32 handle does not take ownership of it.
      VkImportMemoryWin32HandleInfoKHR imfi{VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR};
      imfi.pNext = &mdai;
      imfi.handleType = kShareMemHandle;
      imfi.handle = ex.mem_handle[i];
#else
      VkImportMemoryFdInfoKHR imfi{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
      imfi.pNext = &mdai;
      imfi.handleType = kShareMemHandle;
      imfi.fd = dup(ex.mem_handle[i]);  // the import takes ownership of the fd
#endif
      VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
      mai.pNext = &imfi;
      mai.allocationSize = ex.mem_size[i];
      mai.memoryTypeIndex = type;
      VkDeviceMemory mem;
      if (vkAllocateMemory_(device_, &mai, nullptr, &mem) != VK_SUCCESS) return false;
      if (c_BindImageMemory(device_, shared_img_[i], mem, 0) != VK_SUCCESS) return false;
    }
    if (shared_sem_ == VK_NULL_HANDLE) {
      VkSemaphoreTypeCreateInfo stci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
      stci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
      VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
      sci.pNext = &stci;
      if (c_CreateSemaphore(device_, &sci, nullptr, &shared_sem_) != VK_SUCCESS) return false;
#if defined(_WIN32)
      VkImportSemaphoreWin32HandleInfoKHR isfi{
          VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR};
      isfi.semaphore = shared_sem_;
      isfi.handleType = kShareSemHandle;
      isfi.handle = ex.sem_handle;
#else
      VkImportSemaphoreFdInfoKHR isfi{VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR};
      isfi.semaphore = shared_sem_;
      isfi.handleType = kShareSemHandle;
      isfi.fd = dup(ex.sem_handle);
#endif
      if (c_ImportSemaphoreShare(device_, &isfi) != VK_SUCCESS) return false;
    }
    shared_generation_ = ex.generation;
    REXLOG_INFO("GEVR share: imported {}x{} shared images", ex.width, ex.height);
    return true;
  }

  // Copy the newest shared game frame into a fresh swapchain image. Returns
  // true if a frame was shown (sets image_state_ when it is a new one).
  bool ShareToSwapchain(Swapchain& sc) {
    SharedFrame f;
    {
      std::lock_guard<std::mutex> lock(g_share_mutex);
      f = g_share_latest;
    }
    return CopySharedFrame(sc, f, -1);
  }

  // Copy shared frame `f` into swapchain `sc`. eye = -1 for the mono path
  // (updates image_state_ bookkeeping), 0/1 for a stereo eye.
  bool CopySharedFrame(Swapchain& sc, const SharedFrame& f, int eye) {
    ShareExports ex;
    {
      std::lock_guard<std::mutex> lock(g_share_mutex);
      ex = g_share_exports;
    }
    if (!f.value || !ex.ready || f.generation != ex.generation) return false;
    if (shared_generation_ != ex.generation && !ImportShared(ex)) {
      REXLOG_WARN("GEVR share: import failed; using CPU capture");
      g_share_failed = true;
      return false;
    }
    if (!EnsureSwapchain(sc, f.width, f.height)) return false;
    uint32_t index = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (XR_FAILED(xrAcquireSwapchainImage(sc.handle, &ai, &index))) return false;
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    xrWaitSwapchainImage(sc.handle, &wi);
    VkImage dst = sc.images[index].image;
    VkImage src = shared_img_[f.slot];
    vkWaitForFences_(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
    vkResetFences_(device_, 1, &fence_);
    vkResetCommandBuffer_(cmd_, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer_(cmd_, &bi);
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier b[2] = {{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER},
                                 {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER}};
    // Take the shared image from the game's device...
    b[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    b[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    b[0].dstQueueFamilyIndex = queue_family_;
    b[0].image = src;
    b[0].subresourceRange = range;
    b[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b[1].srcQueueFamilyIndex = b[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b[1].image = dst;
    b[1].subresourceRange = range;
    vkCmdPipelineBarrier_(cmd_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, nullptr, 0, nullptr, 2, b);
    VkImageCopy region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {f.width, f.height, 1};
    c_CmdCopyImage(cmd_, src, VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                   &region);
    // ...and give it back; the swapchain image goes to the runtime.
    b[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b[0].dstAccessMask = 0;
    b[0].srcQueueFamilyIndex = queue_family_;
    b[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
    b[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b[1].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b[1].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    vkCmdPipelineBarrier_(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                              VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                          0, 0, nullptr, 0, nullptr, 2, b);
    vkEndCommandBuffer_(cmd_);
    const uint64_t wait_value = f.value;
    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkTimelineSemaphoreSubmitInfo tssi{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
    tssi.waitSemaphoreValueCount = 1;
    tssi.pWaitSemaphoreValues = &wait_value;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.pNext = &tssi;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &shared_sem_;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd_;
    vkQueueSubmit_(queue_, 1, &si, fence_);
    vkWaitForFences_(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(sc.handle, &ri);
    if (eye >= 0) {
      eye_state_[eye] = f.state;
      eye_value_[eye] = f.value;
      return true;
    }
    if (f.value != uploaded_seq_) {
      uploaded_seq_ = f.value;
      pending_state_ = f.state;
      pending_seq_ = f.value;
      have_image_ = true;
      return true;
    }
    have_image_ = true;
    return false;
  }

  // Stereo: copy the newest left and right frames if both are recent and from
  // the same pair of render passes. Returns true if stereo images are ready.
  bool ShareStereoToSwapchains() {
    SharedFrame l, r, latest;
    {
      std::lock_guard<std::mutex> lock(g_share_mutex);
      l = g_share_eye[0];
      r = g_share_eye[1];
      latest = g_share_latest;
    }
    // Left and right are presented back to back, so the newest of each are
    // adjacent frames (either order, depending on which arrived last).
    const uint64_t diff = l.value > r.value ? l.value - r.value : r.value - l.value;
    if (!l.value || !r.value || diff != 1 || l.generation != r.generation) {
      return false;
    }
    // The pair must also be the newest output. When stereo stops (watch,
    // pause, cutscene) the last pair stays in g_share_eye; without this check
    // the headset kept showing that frozen full-view pair instead of falling
    // back to the mono virtual screen.
    if (latest.value > std::max(l.value, r.value)) return false;
    return CopySharedFrame(screen_, l, 0) && CopySharedFrame(screen_r_, r, 1);
  }

  bool EnsureSwapchain(Swapchain& sc, uint32_t w, uint32_t h) {
    if (sc.handle && sc.width == w && sc.height == h) return true;
    if (sc.handle) {
      xrDestroySwapchain(sc.handle);
      sc = {};
    }
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    ci.format = swap_format_;
    ci.sampleCount = 1;
    ci.width = w;
    ci.height = h;
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    XR_CHECK(xrCreateSwapchain(session_, &ci, &sc.handle));
    uint32_t n = 0;
    XR_CHECK(xrEnumerateSwapchainImages(sc.handle, 0, &n, nullptr));
    sc.images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN2_KHR});
    XR_CHECK(xrEnumerateSwapchainImages(
        sc.handle, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(sc.images.data())));
    sc.width = w;
    sc.height = h;
    REXLOG_INFO("GEVR: swapchain {}x{} ({} images)", w, h, n);
    return true;
  }

  // Copy the latest guest image into the swapchain. Returns false if there is
  // nothing to show yet.
  // Capture thread: grab each newly displayed guest frame from the presenter
  // (a GPU->CPU readback, the slow part) so the headset loop never waits on it.
  void CaptureLoop() {
    rex::ui::RawImage img;
    uint64_t last_seq = ~0ull;
    while (!stop_capture_.load(std::memory_order_relaxed)) {
      const uint64_t seq = g_host_seq.load(std::memory_order_acquire);
      if (ShareActive() || seq == last_seq) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        continue;
      }
      RenderState st;
      {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        st = g_host_state;
      }
      // The presenter is still finishing this frame's guest output right after
      // the swap; capturing immediately sometimes returns a half-written
      // (dark) image.
      const int delay = REXCVAR_GET(ge_vr_capture_delay_ms);
      if (delay > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delay));
      auto* ks = rex::system::kernel_state();
      auto* rt = ks ? ks->emulator() : nullptr;
      auto* gs = rt ? static_cast<rex::graphics::GraphicsSystem*>(rt->graphics_system()) : nullptr;
      auto* pr = gs ? gs->presenter() : nullptr;
      if (!pr || !pr->CaptureGuestOutput(img) || !img.width || !img.height) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        continue;
      }
      // The capture copies the guest output as it was when it started, i.e.
      // frame `seq`, so keep it paired with that frame's state even if newer
      // frames were displayed meanwhile (a capture at 2x takes longer than a
      // frame; discarding those dropped nearly every frame).
      last_seq = seq;
      std::lock_guard<std::mutex> lock(capture_mutex_);
      std::swap(captured_, img);
      captured_state_ = st;
      captured_seq_ = seq;
    }
  }

  // One-time reticle image: a small white ring with a dot, alpha
  // premultiplied, uploaded through the main staging path.
  bool EnsureReticle() {
    if (reticle_.handle) return true;
    constexpr uint32_t kSize = 64;
    if (!EnsureSwapchain(reticle_, kSize, kSize)) return false;
    std::vector<uint8_t> px(kSize * kSize * 4, 0);
    for (uint32_t y = 0; y < kSize; ++y) {
      for (uint32_t x = 0; x < kSize; ++x) {
        const float dx = x + 0.5f - kSize / 2.f, dy = y + 0.5f - kSize / 2.f;
        const float r = std::sqrt(dx * dx + dy * dy);
        float a = 0.f;
        if (r < 4.5f) a = 1.f;                                   // centre dot
        if (r > 22.f && r < 27.f) a = 1.f;                        // ring
        a *= std::fmin(1.f, std::fmax(0.f, 1.f));
        uint8_t* p = &px[(y * kSize + x) * 4];
        p[0] = uint8_t(255 * a * 0.2f);  // greenish white, premultiplied
        p[1] = uint8_t(255 * a);
        p[2] = uint8_t(255 * a * 0.2f);
        p[3] = uint8_t(255 * a);
      }
    }
    return UploadPixels(reticle_, kSize, kSize, px);
  }

  // Upload a premultiplied RGBA image into a swapchain through the main
  // staging buffer, then mark the guest image as needing a fresh upload.
  bool UploadPixels(Swapchain& sc, uint32_t w, uint32_t h, const std::vector<uint8_t>& px) {
    const VkDeviceSize size = px.size();
    if (!EnsureStaging(size)) return false;
    std::memcpy(staging_ptr_, px.data(), size);
    const uint32_t saved_w = image_.width, saved_h = image_.height;
    image_.width = w;
    image_.height = h;
    const bool ok = CopyStagingToSwapchain(sc);
    image_.width = saved_w;
    image_.height = saved_h;
    uploaded_seq_ = ~0ull;  // force the next guest frame into staging again
    have_image_ = false;
    return ok;
  }

  // Message panel: ./ge_msg is polled about twice a second; when it changes,
  // its text is word-wrapped and drawn into the panel image.
  static constexpr uint32_t kMsgW = 768, kMsgH = 448;
  bool msg_font_tried_ = false;
  std::vector<uint8_t> msg_font_data_;
  stbtt_fontinfo msg_font_{};
  std::filesystem::file_time_type msg_mtime_{};
  std::string msg_text_;
  bool msg_visible_ = false;
  bool msg_dirty_ = false;
  int msg_poll_ = 0;
  Swapchain msg_;
  XrCompositionLayerQuad msg_layer_{XR_TYPE_COMPOSITION_LAYER_QUAD};

  bool LoadMsgFont() {
    if (msg_font_tried_) return !msg_font_data_.empty();
    msg_font_tried_ = true;
    for (const char* f : {
#if defined(_WIN32)
                          "C:/Windows/Fonts/consola.ttf", "C:/Windows/Fonts/lucon.ttf",
                          "C:/Windows/Fonts/cour.ttf",
#endif
                          "/usr/share/fonts/google-noto/NotoSansMono-Regular.ttf",
                          "/usr/share/fonts/dejavu-sans-mono-fonts/DejaVuSansMono.ttf",
                          "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
                          "/usr/share/fonts/liberation-mono/LiberationMono-Regular.ttf"}) {
      std::ifstream in(f, std::ios::binary);
      if (!in) continue;
      msg_font_data_.assign(std::istreambuf_iterator<char>(in), {});
      if (stbtt_InitFont(&msg_font_, msg_font_data_.data(),
                         stbtt_GetFontOffsetForIndex(msg_font_data_.data(), 0))) {
        REXLOG_INFO("GEVR: message panel font {}", f);
        return true;
      }
      msg_font_data_.clear();
    }
    REXLOG_WARN("GEVR: no monospace font found; message panel disabled");
    return false;
  }

  // Reads path (small files only); a missing file reads as empty. Returns
  // true when the text changed.
  static bool ReadIfChanged(const char* path, std::filesystem::file_time_type& mtime,
                            std::string& text) {
    std::error_code ec;
    const auto mt = std::filesystem::last_write_time(path, ec);
    if (ec) {
      mtime = {};
      if (text.empty()) return false;
      text.clear();
      return true;
    }
    mtime = mt;  // not trusted on FUSE mounts: always compare the contents
    std::ifstream in(path, std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    std::string t = ss.str();
    while (!t.empty() && (t.back() == '\n' || t.back() == '\r')) t.pop_back();
    if (t == text) return false;
    text = std::move(t);
    return true;
  }

  // ./ge_msg: messages to the player. ./ge_typing: the line the player is
  // typing on the PC (written live by ge_type.py; present only while it runs).
  std::filesystem::file_time_type typing_mtime_{};
  std::string typing_text_;
  bool typing_active_ = false;

  void PollMsgFile() {
    if (++msg_poll_ % 4) return;  // ~every 4 frames, so typing feels live
    std::error_code ec;
    const bool active = std::filesystem::exists("ge_typing", ec);
    if (active != typing_active_) {
      typing_active_ = active;
      msg_dirty_ = true;
    }
    if (ReadIfChanged("ge_typing", typing_mtime_, typing_text_)) msg_dirty_ = true;
    if (msg_poll_ % 32 == 0 && ReadIfChanged("ge_msg", msg_mtime_, msg_text_)) msg_dirty_ = true;
  }

  // Word wrap to cols (ASCII; other bytes become '?').
  static std::vector<std::string> WrapText(const std::string& text, int cols) {
    std::vector<std::string> lines;
    std::string para;
    std::istringstream all(text);
    while (std::getline(all, para)) {
      if (!para.empty() && para.back() == '\r') para.pop_back();
      for (char& c : para) {
        if (c == '\t') c = ' ';
        if (static_cast<unsigned char>(c) < 32 || static_cast<unsigned char>(c) > 126) c = '?';
      }
      if (para.empty()) lines.emplace_back();
      while (!para.empty()) {
        if (int(para.size()) <= cols) {
          lines.push_back(para);
          break;
        }
        size_t cut = para.rfind(' ', cols);
        if (cut == std::string::npos || cut == 0) cut = cols;
        lines.push_back(para.substr(0, cut));
        para.erase(0, cut);
        while (!para.empty() && para.front() == ' ') para.erase(0, 1);
      }
    }
    return lines;
  }

  // Draw the panel into an RGBA image: dark card with an orange border and
  // white monospace text; while ge_type.py runs, an input box along the
  // bottom shows the line being typed (cyan border).
  bool RenderMsg() {
    if (!LoadMsgFont()) return false;
    std::vector<uint8_t> px(kMsgW * kMsgH * 4, 0);
    constexpr int kBorder = 4, kPad = 14, kInputRows = 2;
    const float px_h = 26.f;
    const float scale = stbtt_ScaleForPixelHeight(&msg_font_, px_h);
    int asc = 0, desc = 0, gap = 0, adv = 0, lsb = 0;
    stbtt_GetFontVMetrics(&msg_font_, &asc, &desc, &gap);
    stbtt_GetCodepointHMetrics(&msg_font_, 'M', &adv, &lsb);
    const float advance = adv * scale;
    const int line_h = int((asc - desc + gap) * scale + 2.f);
    const int cols = int((kMsgW - 2 * kPad) / advance);
    // Input box geometry (y range), only while typing is active.
    const int input_h = typing_active_ ? kInputRows * line_h + 2 * kPad : 0;
    const int input_top = int(kMsgH) - input_h;

    auto fill = [&](int x0, int y0, int x1, int y1, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
      for (int y = std::max(0, y0); y < std::min(int(kMsgH), y1); ++y)
        for (int x = std::max(0, x0); x < std::min(int(kMsgW), x1); ++x) {
          uint8_t* p = &px[(size_t(y) * kMsgW + x) * 4];
          p[0] = r; p[1] = g; p[2] = b; p[3] = a;
        }
    };
    auto frame = [&](int x0, int y0, int x1, int y1, uint8_t r, uint8_t g, uint8_t b) {
      fill(x0, y0, x1, y0 + kBorder, r, g, b, 255);
      fill(x0, y1 - kBorder, x1, y1, r, g, b, 255);
      fill(x0, y0, x0 + kBorder, y1, r, g, b, 255);
      fill(x1 - kBorder, y0, x1, y1, r, g, b, 255);
    };
    fill(0, 0, kMsgW, kMsgH, 0, 0, 0, 215);
    frame(0, 0, kMsgW, input_h ? input_top + kBorder : kMsgH, 255, 140, 0);
    if (input_h) frame(0, input_top, kMsgW, kMsgH, 0, 200, 255);

    std::vector<uint8_t> glyph;
    auto draw_line = [&](const std::string& line, int top, int clip_y0, int clip_y1) {
      const int base_y = top + int(asc * scale);
      for (size_t ci = 0; ci < line.size(); ++ci) {
        const int cp = line[ci];
        if (cp == ' ') continue;
        int x0, y0, x1, y1;
        stbtt_GetCodepointBitmapBox(&msg_font_, cp, scale, scale, &x0, &y0, &x1, &y1);
        const int gw = x1 - x0, gh = y1 - y0;
        if (gw <= 0 || gh <= 0) continue;
        glyph.assign(size_t(gw) * gh, 0);
        stbtt_MakeCodepointBitmap(&msg_font_, glyph.data(), gw, gh, gw, scale, scale, cp);
        const int ox = kPad + int(ci * advance) + x0, oy = base_y + y0;
        for (int gy = 0; gy < gh; ++gy) {
          for (int gx = 0; gx < gw; ++gx) {
            const int X = ox + gx, Y = oy + gy;
            if (X < kBorder || X >= int(kMsgW) - kBorder || Y < clip_y0 || Y >= clip_y1) continue;
            const float a = glyph[size_t(gy) * gw + gx] / 255.f;
            if (a <= 0.f) continue;
            uint8_t* p = &px[(size_t(Y) * kMsgW + X) * 4];
            // Premultiplied "over": white text onto the card.
            for (int k = 0; k < 3; ++k) p[k] = uint8_t(255.f * a + p[k] * (1.f - a));
            p[3] = uint8_t(255.f * a + p[3] * (1.f - a));
          }
        }
      }
    };

    // Messages: as many lines as fit above the input box.
    const int msg_bottom = (input_h ? input_top : int(kMsgH)) - kPad;
    const int rows = std::max(1, (msg_bottom - kPad) / line_h);
    std::vector<std::string> lines = WrapText(msg_text_, cols);
    if (int(lines.size()) > rows) {
      lines.resize(rows);
      lines.back() = lines.back().substr(0, std::max(0, cols - 3)) + "...";
    }
    for (size_t li = 0; li < lines.size(); ++li)
      draw_line(lines[li], kPad + int(li) * line_h, kBorder, msg_bottom + kPad - kBorder);

    // Input: the tail of the typed line, with a cursor.
    if (input_h) {
      std::vector<std::string> in = WrapText("> " + typing_text_ + "_", cols);
      if (int(in.size()) > kInputRows) in.erase(in.begin(), in.end() - kInputRows);
      for (size_t li = 0; li < in.size(); ++li)
        draw_line(in[li], input_top + kPad + int(li) * line_h, input_top + kBorder,
                  int(kMsgH) - kBorder);
    }
    if (!EnsureSwapchain(msg_, kMsgW, kMsgH)) return false;
    return UploadPixels(msg_, kMsgW, kMsgH, px);
  }

  // Adds the panel layer (above the left controller, tilted toward the eyes).
  // Look-down placement: yaw the panel follows (only when the head turns
  // well away from it, so it doesn't swim with small head movements).
  float msg_yaw_ = 0.f;
  bool msg_yaw_set_ = false;

  void AddMsgLayer(std::vector<XrCompositionLayerBaseHeader*>& layers, const XrView* views,
                   bool views_ok) {
    const bool on_hand = REXCVAR_GET(ge_vr_msg_on_hand);
    if (!REXCVAR_GET(ge_vr_msg_panel)) return;
    if (on_hand && (!actions_ready_ || hand_space_[0] == XR_NULL_HANDLE)) return;
    if (!on_hand && !views_ok) return;
    PollMsgFile();
    if (msg_dirty_) {
      msg_dirty_ = false;
      msg_visible_ = (!msg_text_.empty() || typing_active_) && RenderMsg();
    }
    if (!msg_visible_) return;
    msg_layer_ = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    msg_layer_.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    msg_layer_.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    msg_layer_.subImage.swapchain = msg_.handle;
    msg_layer_.subImage.imageRect = {{0, 0}, {int32_t(kMsgW), int32_t(kMsgH)}};
    const float w = static_cast<float>(REXCVAR_GET(ge_vr_msg_width));
    msg_layer_.size = {w, w * float(kMsgH) / float(kMsgW)};
    if (!on_hand) {
      // Low in front of the user, facing the eyes, like a laptop on your lap.
      float hy = 0, hp = 0, hr = 0;
      QuatToYawPitchRoll(views[0].pose.orientation, hy, hp, hr);
      float diff = hy - msg_yaw_;
      if (diff > 180.f) diff -= 360.f;
      if (diff < -180.f) diff += 360.f;
      if (!msg_yaw_set_ || std::fabs(diff) > 35.f) {
        msg_yaw_ = hy;
        msg_yaw_set_ = true;
      }
      const float down = static_cast<float>(REXCVAR_GET(ge_vr_msg_down));
      const float fwd = static_cast<float>(REXCVAR_GET(ge_vr_msg_forward));
      const float ry = msg_yaw_ * 0.017453292519943295f;
      const XrVector3f& e0 = views[0].pose.position;
      const XrVector3f& e1 = views[1].pose.position;
      msg_layer_.space = local_space_;
      msg_layer_.pose.position = {0.5f * (e0.x + e1.x) - std::sin(ry) * fwd,
                                  0.5f * (e0.y + e1.y) - down,
                                  0.5f * (e0.z + e1.z) - std::cos(ry) * fwd};
      // Face the eyes: pitch the card up by the angle it is seen at.
      const float tilt = std::atan2(down, fwd) * 57.29577951308232f;
      msg_layer_.pose.orientation = YawPitchToQuat(msg_yaw_, -tilt);
      layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&msg_layer_));
      return;
    }
    msg_layer_.space = hand_space_[0];
    // Aim space: -Z along the controller, +Y up. By default the card hangs
    // below the controller, tilted about X so it faces up toward the eyes.
    const float a = static_cast<float>(REXCVAR_GET(ge_vr_msg_tilt)) * 0.017453292519943295f;
    msg_layer_.pose.orientation = {std::sin(0.5f * a), 0.f, 0.f, std::cos(0.5f * a)};
    msg_layer_.pose.position = {0.f, static_cast<float>(REXCVAR_GET(ge_vr_msg_y)),
                                static_cast<float>(REXCVAR_GET(ge_vr_msg_z))};
    layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&msg_layer_));
  }

  // Copy the staging buffer (the current image) into a newly acquired
  // swapchain image and release it.
  bool CopyStagingToSwapchain(Swapchain& sc) {
    uint32_t index = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    XR_CHECK(xrAcquireSwapchainImage(sc.handle, &ai, &index));
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    XR_CHECK(xrWaitSwapchainImage(sc.handle, &wi));

    VkImage img = sc.images[index].image;
    vkWaitForFences_(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
    vkResetFences_(device_, 1, &fence_);
    vkResetCommandBuffer_(cmd_, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer_(cmd_, &bi);
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier_(cmd_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {image_.width, image_.height, 1};
    vkCmdCopyBufferToImage_(cmd_, staging_, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    // Hand the image back in the layout the runtime expects for colour images.
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    vkCmdPipelineBarrier_(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, nullptr, 0, nullptr,
                          1, &b);
    vkEndCommandBuffer_(cmd_);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd_;
    vkQueueSubmit_(queue_, 1, &si, fence_);
    // The runtime reads the image after release; make sure the copy is done.
    vkWaitForFences_(device_, 1, &fence_, VK_TRUE, UINT64_MAX);

    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    XR_CHECK(xrReleaseSwapchainImage(sc.handle, &ri));
    return true;
  }

  // Upload the most recent captured frame (if newer than the last upload).
  bool UploadGuestImage(Swapchain& sc) {
    bool fresh = false;
    {
      std::lock_guard<std::mutex> lock(capture_mutex_);
      if (captured_.width && captured_seq_ != uploaded_seq_) {
        std::swap(image_, captured_);
        pending_state_ = captured_state_;
        pending_seq_ = captured_seq_;
        fresh = true;
      }
    }
    if (!fresh) {
      // No new game frame: hand the runtime a fresh copy of the previous one
      // anyway (some runtimes don't cope well with an image being re-shown
      // without a new acquire/release).
      if (!have_image_ || !staging_size_) return false;
      return CopyStagingToSwapchain(sc) && false;
    }
    if (!EnsureSwapchain(sc, image_.width, image_.height)) return false;
    const VkDeviceSize size = VkDeviceSize(image_.width) * image_.height * 4;
    if (!EnsureStaging(size)) return false;

    // Tightly pack rows (the capture may be padded to its stride). Alpha is
    // left as captured: layers are submitted without the source-alpha blend
    // flag, so the compositor treats them as opaque.
    auto* dst = static_cast<uint8_t*>(staging_ptr_);
    const size_t row_bytes = size_t(image_.width) * 4;
    if (image_.stride == row_bytes) {
      std::memcpy(dst, image_.data.data(), row_bytes * image_.height);
    } else {
      for (uint32_t y = 0; y < image_.height; ++y) {
        std::memcpy(dst + y * row_bytes, image_.data.data() + size_t(y) * image_.stride,
                    row_bytes);
      }
    }
    const bool bgra = swap_format_ == VK_FORMAT_B8G8R8A8_SRGB;
    if (bgra) {
      for (VkDeviceSize i = 0; i < size; i += 4) std::swap(dst[i], dst[i + 2]);
    }

    if (!CopyStagingToSwapchain(sc)) return false;
    have_image_ = true;
    return true;
  }

  // ------------------------------------------------------------------ Loop --
  // Session events are handled on their own thread: while the headset sleeps,
  // xrWaitFrame can block the frame loop indefinitely, and the stop/ready
  // transitions must still be answered or the session gets stuck ("waiting for
  // an application" on the headset).
  void EventLoop() {
    while (!exit_.load(std::memory_order_relaxed)) {
      bool exit = false;
      HandleEvents(exit);
      if (exit) exit_ = true;
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }

  void HandleEvents(bool& exit) {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(instance_, &ev) == XR_SUCCESS) {
      if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
        auto* sc = reinterpret_cast<XrEventDataSessionStateChanged*>(&ev);
        state_ = sc->state;
        const XrSessionState st = sc->state;
        if (st == XR_SESSION_STATE_FOCUSED) had_focus_ = true;
        REXLOG_INFO("GEVR: session state {}", static_cast<int>(st));
        if (st == XR_SESSION_STATE_READY) {
          XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
          bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
          if (XR_SUCCEEDED(xrBeginSession(session_, &bi))) running_ = true;
        } else if (st == XR_SESSION_STATE_STOPPING) {
          running_ = false;
          xrEndSession(session_);
        } else if (st == XR_SESSION_STATE_EXITING || st == XR_SESSION_STATE_LOSS_PENDING) {
          exit = true;
        }
      } else if (ev.type == XR_TYPE_EVENT_DATA_USER_PRESENCE_CHANGED_EXT) {
        const bool present =
            reinterpret_cast<XrEventDataUserPresenceChangedEXT*>(&ev)->isUserPresent == XR_TRUE;
        REXLOG_INFO("GEVR: headset {}", present ? "put on" : "taken off");
        presence_since_ms_.store(present ? NowMs() : 0, std::memory_order_relaxed);
      } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
        exit = true;
      }
      ev = {XR_TYPE_EVENT_DATA_BUFFER};
    }
  }

  void Loop() {
    event_thread_ = std::thread([this] { EventLoop(); });
    while (!exit_.load(std::memory_order_relaxed)) {
      // After the headset sleeps, WiVRn can leave this session synchronized
      // (frozen image in the headset) even once it is worn again. If the
      // headset has been back on for a few seconds and we still aren't
      // visible, rebuild the session; the supervisor makes a fresh one.
      {
        const int64_t since = presence_since_ms_.load(std::memory_order_relaxed);
        const XrSessionState st = state_.load(std::memory_order_relaxed);
        if (had_focus_ && since && NowMs() - since > 3000 && st != XR_SESSION_STATE_VISIBLE &&
            st != XR_SESSION_STATE_FOCUSED) {
          REXLOG_INFO("GEVR: headset is back on but the session stayed in state {}; rebuilding",
                      static_cast<int>(st));
          exit_ = true;
          break;
        }
      }
      if (!running_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        continue;
      }
      ReadActions();
      XrFrameWaitInfo fwi{XR_TYPE_FRAME_WAIT_INFO};
      XrFrameState fs{XR_TYPE_FRAME_STATE};
      const auto t_wait0 = std::chrono::steady_clock::now();
      if (REXCVAR_GET(ge_vr_restart)) {
        rex::cvar::SetFlagByName("ge_vr_restart", "false");
        REXLOG_INFO("GEVR: restart requested");
        exit_ = true;
        break;
      }
      const XrResult wait_result = xrWaitFrame(session_, &fwi, &fs);
      if (wait_result == XR_ERROR_SESSION_LOST || wait_result == XR_ERROR_INSTANCE_LOST) {
        REXLOG_WARN("GEVR: xrWaitFrame reports the session/instance lost ({}); rebuilding",
                    static_cast<int>(wait_result));
        exit_ = true;
        break;
      }
      if (XR_FAILED(wait_result)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        continue;
      }
      const auto t_wait1 = std::chrono::steady_clock::now();
      double upload_ms = 0;
      XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
      xrBeginFrame(session_, &fbi);

      // Locate the eyes at the predicted display time and publish the head
      // orientation for the camera hook.
      XrViewLocateInfo vli{XR_TYPE_VIEW_LOCATE_INFO};
      vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
      vli.displayTime = fs.predictedDisplayTime;
      vli.space = local_space_;
      XrViewState vs{XR_TYPE_VIEW_STATE};
      XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
      uint32_t view_count = 0;
      bool views_ok = XR_SUCCEEDED(xrLocateViews(session_, &vli, &vs, 2, &view_count, views)) &&
                      view_count == 2 &&
                      (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT);
      if (views_ok) {
        // Head orientation = either eye's orientation (they share it).
        HeadState h;
        QuatToYawPitchRoll(views[0].pose.orientation, h.yaw, h.pitch, h.roll);
        h.valid = true;
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_head = h;
      }
      g_active.store(views_ok, std::memory_order_relaxed);
      if (actions_ready_ && hand_space_[1] != XR_NULL_HANDLE) {
        XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
        HandAim ha;
        if (XR_SUCCEEDED(xrLocateSpace(hand_space_[1], local_space_, fs.predictedDisplayTime,
                                       &loc)) &&
            (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
          // Aim ray = the pose's -Z axis.
          const XrQuaternionf& q = loc.pose.orientation;
          float dir[3] = {-(2.f * (q.x * q.z + q.w * q.y)), -(2.f * (q.y * q.z - q.w * q.x)),
                          -(1.f - 2.f * (q.x * q.x + q.y * q.y))};
          const bool pos_ok = (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0;
          float pos[3] = {loc.pose.position.x, loc.pose.position.y, loc.pose.position.z};
          if (REXCVAR_GET(ge_vr_aim_smooth)) {
            aim_smoother_.Apply(dir, pos, pos_ok,
                                static_cast<float>(REXCVAR_GET(ge_vr_aim_smooth_min_hz)),
                                static_cast<float>(REXCVAR_GET(ge_vr_aim_smooth_beta)));
          } else {
            aim_smoother_.Reset();
          }
          const float fx = dir[0], fy = dir[1], fz = dir[2];
          constexpr float kRad2Deg = 57.29577951308232f;
          ha.yaw = std::atan2(-fx, -fz) * kRad2Deg;
          ha.pitch = std::asin(std::fmax(-1.f, std::fmin(1.f, fy))) * kRad2Deg;
          ha.valid = true;
          ha.dx = fx; ha.dy = fy; ha.dz = fz;
          if ((loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) && views_ok) {
            ha.hx = pos[0];
            ha.hy = pos[1];
            ha.hz = pos[2];
            ha.ex = 0.5f * (views[0].pose.position.x + views[1].pose.position.x);
            ha.ey = 0.5f * (views[0].pose.position.y + views[1].pose.position.y);
            ha.ez = 0.5f * (views[0].pose.position.z + views[1].pose.position.z);
            ha.have_pos = true;
          }
        }
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_hand_aim = ha;
      }


      std::vector<XrCompositionLayerBaseHeader*> layers;
      XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
      XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
      XrCompositionLayerProjectionView pviews[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW},
                                                    {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
      if (fs.shouldRender) {
        const auto t_up0 = std::chrono::steady_clock::now();
        const bool shared = ShareActive();
        stereo_ready_ = shared && REXCVAR_GET(ge_vr_stereo) && ShareStereoToSwapchains();
        if (REXCVAR_GET(ge_vr_debug_log)) {
          // Diagnostic: how many headset frames were genuinely stereo.
          static int n_stereo = 0, n_total = 0;
          static auto t0 = std::chrono::steady_clock::now();
          ++n_total;
          n_stereo += stereo_ready_;
          if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(2)) {
            SharedFrame l, r, latest;
            {
              std::lock_guard<std::mutex> lock(g_share_mutex);
              l = g_share_eye[0];
              r = g_share_eye[1];
              latest = g_share_latest;
            }
            REXLOG_INFO("GEVRSTEREO {}/{} stereo | L v={} eye={} imm={} yaw={:.1f} pitch={:.1f} fov={:.1f} "
                        "| R v={} eye={} imm={} yaw={:.1f} pitch={:.1f} fov={:.1f} | screen_r={}x{}",
                        n_stereo, n_total, l.value, l.state.eye, l.state.immersive, l.state.yaw,
                        l.state.pitch, l.state.fov_v, r.value, r.state.eye, r.state.immersive,
                        r.state.yaw, r.state.pitch, r.state.fov_v, screen_r_.width,
                        screen_r_.height);
            n_stereo = n_total = 0;
            t0 = std::chrono::steady_clock::now();
          }
        }
        if (stereo_ready_) {
          have_image_ = true;
          image_state_ = eye_state_[0];
        } else if (shared ? ShareToSwapchain(screen_) : UploadGuestImage(screen_)) {
          upload_ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - t_up0).count();
          const RenderState& st = pending_state_;
          // Diagnostic: a large jump in declared orientation between two
          // consecutive displayed frames.
          if (REXCVAR_GET(ge_vr_debug_log) && st.immersive && image_state_.immersive) {
            float dy = st.yaw - image_state_.yaw;
            if (dy > 180.f) dy -= 360.f;
            if (dy < -180.f) dy += 360.f;
            const float dp = st.pitch - image_state_.pitch;
            if (std::fabs(dy) > 8.f || std::fabs(dp) > 8.f) {
              REXLOG_INFO("GEVRJUMP seq={} dyaw={:.1f} dpitch={:.1f} queue={}", pending_seq_, dy,
                          dp, QueueDepth());
            }
          }
          uploaded_seq_ = pending_seq_;
          image_state_ = st;
        }
      }
      const RenderState& presented = image_state_;
      const bool immersive =
          REXCVAR_GET(ge_vr_immersive) && presented.immersive && views_ok && have_image_;
      if (fs.shouldRender && immersive) {
        // Mono for now: both eyes get the same image, declared with the exact
        // orientation and frustum it was rendered with, so the compositor's
        // reprojection keeps the world stable (and adds head roll).
        constexpr float kDeg2Rad = 0.017453292519943295f;
        const float corr = static_cast<float>(REXCVAR_GET(ge_vr_fov_correction));
        const float half_v = 0.5f * presented.fov_v * kDeg2Rad;
        const float aspect = float(screen_.width) / float(screen_.height);
        const float half_h = std::atan(std::tan(half_v) * aspect);
        const XrQuaternionf orient = YawPitchToQuat(presented.yaw, presented.pitch);
        for (int eye = 0; eye < 2; ++eye) {
          // In stereo each eye shows its own render pass, declared with the
          // state it was rendered with.
          const RenderState& es = stereo_ready_ ? eye_state_[eye] : presented;
          pviews[eye].pose.orientation = stereo_ready_ ? YawPitchToQuat(es.yaw, es.pitch) : orient;
          pviews[eye].pose.position = views[eye].pose.position;
          const float voff = static_cast<float>(REXCVAR_GET(ge_vr_vertical_offset)) * kDeg2Rad;
          pviews[eye].fov = {-half_h * corr, half_h * corr, half_v * corr + voff,
                             -half_v * corr + voff};
          pviews[eye].subImage.swapchain =
              (stereo_ready_ && eye == 1) ? screen_r_.handle : screen_.handle;
          pviews[eye].subImage.imageRect = {{0, 0},
                                            {int32_t(screen_.width), int32_t(screen_.height)}};
        }
        proj.space = local_space_;
        proj.viewCount = 2;
        proj.views = pviews;
        layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&proj));
        // Reticle on the ray from the eyes through the game's crosshair for
        // this frame, a fixed distance out.
        if (REXCVAR_GET(ge_vr_reticle) && presented.crosshair && EnsureReticle()) {
          const float tx = presented.cx * std::tan(half_h) * corr;
          const float ty = -presented.cy * std::tan(half_v) * corr;
          // Rotate (tx, ty, -1) by the frame orientation.
          const XrQuaternionf& q = orient;
          const float vx = tx, vy = ty, vz = -1.f;
          const float ix = q.w * vx + q.y * vz - q.z * vy, iy = q.w * vy + q.z * vx - q.x * vz,
                      iz = q.w * vz + q.x * vy - q.y * vx, iw = -q.x * vx - q.y * vy - q.z * vz;
          float dx = ix * q.w + iw * -q.x + iy * -q.z - iz * -q.y;
          float dy = iy * q.w + iw * -q.y + iz * -q.x - ix * -q.z;
          float dz = iz * q.w + iw * -q.z + ix * -q.y - iy * -q.x;
          const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
          dx /= len; dy /= len; dz /= len;
          // Distance along the ray: the probe measures view-axis depth, and
          // the ray (tx, ty, -1) has view-axis component 1/len.
          float kDist = static_cast<float>(REXCVAR_GET(ge_vr_reticle_distance));
          if (REXCVAR_GET(ge_vr_reticle_auto_depth)) {
            const float z = depth::g_depth_m.load(std::memory_order_relaxed);
            const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch())
                                       .count();
            if (z > 0.f && now_ms - depth::g_depth_time_ms.load(std::memory_order_relaxed) < 750) {
              kDist = z * std::sqrt(tx * tx + ty * ty + 1.f);
            }
          }
          const XrVector3f& e0 = views[0].pose.position;
          const XrVector3f& e1 = views[1].pose.position;
          reticle_layer_ = {XR_TYPE_COMPOSITION_LAYER_QUAD};
          reticle_layer_.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
          reticle_layer_.space = local_space_;
          reticle_layer_.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
          reticle_layer_.subImage.swapchain = reticle_.handle;
          reticle_layer_.subImage.imageRect = {{0, 0}, {int32_t(reticle_.width), int32_t(reticle_.height)}};
          reticle_layer_.pose.position = {0.5f * (e0.x + e1.x) + dx * kDist,
                                          0.5f * (e0.y + e1.y) + dy * kDist,
                                          0.5f * (e0.z + e1.z) + dz * kDist};
          constexpr float kRad2Deg = 57.29577951308232f;
          reticle_layer_.pose.orientation =
              YawPitchToQuat(std::atan2(-dx, -dz) * kRad2Deg, std::asin(dy) * kRad2Deg);
          const float sz = 2.f * kDist *
                           std::tan(0.5f * static_cast<float>(REXCVAR_GET(ge_vr_reticle_size)) *
                                    kDeg2Rad);
          reticle_layer_.size = {sz, sz};
          layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&reticle_layer_));
        }
      } else if (fs.shouldRender) {
        if (have_image_) {
          const float w = static_cast<float>(REXCVAR_GET(ge_vr_screen_width));
          quad.space = local_space_;
          quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
          quad.subImage.swapchain = screen_.handle;
          quad.subImage.imageRect = {{0, 0},
                                     {int32_t(screen_.width), int32_t(screen_.height)}};
          // Place the screen in front of where the user currently faces each
          // time the view switches to it (yaw only, at head height), so it is
          // never left behind after head-tracked play or a recenter.
          if ((!screen_placed_ || last_layer_immersive_) && views_ok) {
            float hy = 0, hp = 0, hr = 0;
            QuatToYawPitchRoll(views[0].pose.orientation, hy, hp, hr);
            const float d = static_cast<float>(REXCVAR_GET(ge_vr_screen_distance));
            const float ry = hy * 0.017453292519943295f;
            const XrVector3f& e0 = views[0].pose.position;
            const XrVector3f& e1 = views[1].pose.position;
            screen_pose_.orientation = YawPitchToQuat(hy, 0.f);
            screen_pose_.position = {0.5f * (e0.x + e1.x) - std::sin(ry) * d,
                                     0.5f * (e0.y + e1.y),
                                     0.5f * (e0.z + e1.z) - std::cos(ry) * d};
            screen_placed_ = true;
          }
          quad.pose = screen_pose_;
          quad.size = {w, w * float(screen_.height) / float(screen_.width)};
          layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&quad));
        }
      }
      if (fs.shouldRender && have_image_) last_layer_immersive_ = immersive;
      if (fs.shouldRender) AddMsgLayer(layers, views, views_ok);
      XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
      fei.displayTime = fs.predictedDisplayTime;
      fei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
      fei.layerCount = static_cast<uint32_t>(layers.size());
      fei.layers = layers.data();
      const XrResult end_result = xrEndFrame(session_, &fei);
      if (end_result == XR_ERROR_SESSION_LOST || end_result == XR_ERROR_INSTANCE_LOST) {
        REXLOG_WARN("GEVR: xrEndFrame reports the session/instance lost ({}); rebuilding",
                    static_cast<int>(end_result));
        exit_ = true;
        break;
      }
      {
        // Diagnostic: log VR frames far slower than the headset interval.
        const auto now = std::chrono::steady_clock::now();
        const double frame_ms =
            std::chrono::duration<double, std::milli>(now - last_frame_end_).count();
        const double wait_ms =
            std::chrono::duration<double, std::milli>(t_wait1 - t_wait0).count();
        if (REXCVAR_GET(ge_vr_debug_log) && last_frame_end_.time_since_epoch().count() &&
            frame_ms > 30.0) {
          REXLOG_INFO("GEVRHITCH frame={:.1f}ms wait={:.1f}ms upload={:.1f}ms", frame_ms, wait_ms,
                      upload_ms);
        }
        last_frame_end_ = now;
      }
    }
    event_thread_.join();
    REXLOG_INFO("GEVR: session ended");
  }

  // OpenXR
  XrInstance instance_ = XR_NULL_HANDLE;
  XrSystemId system_ = XR_NULL_SYSTEM_ID;
  XrSession session_ = XR_NULL_HANDLE;
  XrSpace local_space_ = XR_NULL_HANDLE;
  std::atomic<XrSessionState> state_{XR_SESSION_STATE_UNKNOWN};
  bool has_presence_ext_ = false;
  std::atomic<bool> had_focus_{false};
  std::atomic<int64_t> presence_since_ms_{0};  // when the headset was put on; 0 = off/unknown
  static int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  }
  std::atomic<bool> running_{false};
  std::atomic<bool> exit_{false};
  std::thread event_thread_;
  int64_t swap_format_ = 0;
  Swapchain screen_;
  Swapchain reticle_;
  Swapchain screen_r_;  // right eye (stereo)
  RenderState eye_state_[2];
  uint64_t eye_value_[2] = {0, 0};
  bool stereo_ready_ = false;
  XrCompositionLayerQuad reticle_layer_{XR_TYPE_COMPOSITION_LAYER_QUAD};
  AimSmoother aim_smoother_;
  std::string runtime_name_;
  PFN_xrGetVulkanGraphicsRequirements2KHR xrGetVulkanGraphicsRequirements2KHR_ = nullptr;
  PFN_xrCreateVulkanInstanceKHR xrCreateVulkanInstanceKHR_ = nullptr;
  PFN_xrGetVulkanGraphicsDevice2KHR xrGetVulkanGraphicsDevice2KHR_ = nullptr;
  PFN_xrCreateVulkanDeviceKHR xrCreateVulkanDeviceKHR_ = nullptr;
  // Controllers
  XrActionSet action_set_ = XR_NULL_HANDLE;
  XrPath hand_paths_[2] = {XR_NULL_PATH, XR_NULL_PATH};
  XrAction a_move_ = XR_NULL_HANDLE, a_turn_ = XR_NULL_HANDLE, a_fire_ = XR_NULL_HANDLE,
           a_aim_ = XR_NULL_HANDLE, a_a_ = XR_NULL_HANDLE, a_b_ = XR_NULL_HANDLE,
           a_x_ = XR_NULL_HANDLE, a_y_ = XR_NULL_HANDLE, a_grip_l_ = XR_NULL_HANDLE,
           a_grip_r_ = XR_NULL_HANDLE, a_click_l_ = XR_NULL_HANDLE, a_click_r_ = XR_NULL_HANDLE,
           a_menu_ = XR_NULL_HANDLE, a_hand_aim_ = XR_NULL_HANDLE;
  XrSpace hand_space_[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
  bool actions_ready_ = false;
  // GPU frame sharing (consumer side)
  bool share_supported_ = false;
  PFN_vkCreateImage c_CreateImage = nullptr;
  PFN_vkGetImageMemoryRequirements c_GetImageMemoryRequirements = nullptr;
  PFN_vkBindImageMemory c_BindImageMemory = nullptr;
  PFN_vkCreateSemaphore c_CreateSemaphore = nullptr;
#if defined(_WIN32)
  PFN_vkImportSemaphoreWin32HandleKHR c_ImportSemaphoreShare = nullptr;
#else
  PFN_vkImportSemaphoreFdKHR c_ImportSemaphoreShare = nullptr;
#endif
  PFN_vkCmdCopyImage c_CmdCopyImage = nullptr;
  VkImage shared_img_[kShareSlots] = {};
  VkSemaphore shared_sem_ = VK_NULL_HANDLE;
  uint64_t shared_generation_ = 0;
  // Vulkan
  VkInstance vk_instance_ = VK_NULL_HANDLE;
  VkPhysicalDevice phys_ = VK_NULL_HANDLE;
  VkDevice device_ = VK_NULL_HANDLE;
  uint32_t queue_family_ = 0;
  VkQueue queue_ = VK_NULL_HANDLE;
  VkCommandPool cmd_pool_ = VK_NULL_HANDLE;
  VkCommandBuffer cmd_ = VK_NULL_HANDLE;
  VkFence fence_ = VK_NULL_HANDLE;
  VkBuffer staging_ = VK_NULL_HANDLE;
  VkDeviceMemory staging_mem_ = VK_NULL_HANDLE;
  VkDeviceSize staging_size_ = 0;
  void* staging_ptr_ = nullptr;
  // Frame data
  rex::ui::RawImage image_;
  bool have_image_ = false;
  uint64_t uploaded_seq_ = ~0ull;
  XrPosef screen_pose_{{0, 0, 0, 1}, {0, 0, -2}};
  bool screen_placed_ = false;
  bool last_layer_immersive_ = false;
  std::mutex capture_mutex_;
  rex::ui::RawImage captured_;
  RenderState captured_state_, pending_state_;
  uint64_t captured_seq_ = ~0ull, pending_seq_ = ~0ull;
  std::atomic<bool> stop_capture_{false};
  std::thread capture_thread_;
  std::chrono::steady_clock::time_point last_frame_end_{};
  RenderState image_state_;
};

}  // namespace

bool IsActive() { return g_active.load(std::memory_order_relaxed); }

bool GetHandAimAngles(float& yaw_deg, float& pitch_deg) {
  if (!REXCVAR_GET(ge_vr_motion_aim)) return false;
  HandAim ha;
  {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    ha = g_hand_aim;
  }
  if (!ha.valid) return false;
  yaw_deg = ha.yaw;
  pitch_deg = ha.pitch;
  // Hand-offset (parallax) correction: the gun ray starts at the hand, a
  // few tens of cm below and beside the eyes. Aim the view-space crosshair at
  // the point where the hand ray reaches the depth of what is under the
  // crosshair (measured from the stereo pair), not parallel to the hand ray.
  if (REXCVAR_GET(ge_vr_aim_parallax) && ha.have_pos) {
    float dist = static_cast<float>(REXCVAR_GET(ge_vr_reticle_distance));
    const float z = depth::g_depth_m.load(std::memory_order_relaxed);
    const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
    if (z > 0.f && now_ms - depth::g_depth_time_ms.load(std::memory_order_relaxed) < 750) dist = z;
    const float px = ha.hx + ha.dx * dist - ha.ex;
    const float py = ha.hy + ha.dy * dist - ha.ey;
    const float pz = ha.hz + ha.dz * dist - ha.ez;
    const float len = std::sqrt(px * px + py * py + pz * pz);
    if (len > 0.05f) {
      constexpr float kRad2Deg = 57.29577951308232f;
      yaw_deg = std::atan2(-px, -pz) * kRad2Deg;
      pitch_deg = std::asin(std::fmax(-1.f, std::fmin(1.f, py / len))) * kRad2Deg;
    }
  }
  return true;
}

bool AimFlipY() { return REXCVAR_GET(ge_vr_aim_flip_y); }

bool GetPad(PadState& out) {
  std::lock_guard<std::mutex> lock(g_state_mutex);
  out = g_pad;
  return g_pad.valid;
}
bool ImmersiveWanted() { return REXCVAR_GET(ge_vr_immersive); }
bool AutoAimWanted() { return REXCVAR_GET(ge_vr_auto_aim); }
float ReclineDeg() { return static_cast<float>(REXCVAR_GET(ge_vr_recline)); }
float ImmersiveFov() { return static_cast<float>(REXCVAR_GET(ge_vr_fov)); }
float AimFovV() { return static_cast<float>(REXCVAR_GET(ge_vr_aim_fov)); }
float AimAspect() { return static_cast<float>(REXCVAR_GET(ge_vr_aim_aspect)); }

bool GetHeadAngles(float& yaw_deg, float& pitch_deg, float& roll_deg) {
  std::lock_guard<std::mutex> lock(g_state_mutex);
  if (!g_head.valid) return false;
  yaw_deg = g_head.yaw;
  pitch_deg = g_head.pitch;
  roll_deg = g_head.roll;
  return true;
}

void SetTickRenderState(bool immersive, float yaw_deg, float pitch_deg, float fov_v_deg) {
  std::lock_guard<std::mutex> lock(g_state_mutex);
  g_tick_state.immersive = immersive;
  g_tick_state.yaw = yaw_deg;
  g_tick_state.pitch = pitch_deg;
  g_tick_state.fov_v = fov_v_deg;
  g_tick_state.crosshair = false;
}

void SetTickCrosshair(bool valid, float x, float y) {
  std::lock_guard<std::mutex> lock(g_state_mutex);
  g_tick_state.crosshair = valid;
  g_tick_state.cx = x;
  g_tick_state.cy = y;
}

void SetStereoReplay(bool immersive) {
  // ge_vr_replay_test: replay even without head-tracked play (desktop
  // measurements of the replay cost; the desktop window shows the right eye).
  rex::graphics::SetStereoReplayEnabled(
      (immersive || REXCVAR_GET(ge_vr_replay_test)) && REXCVAR_GET(ge_vr_stereo));
}


float AimPitchOffset() { return static_cast<float>(REXCVAR_GET(ge_vr_aim_pitch_offset)); }

void OnGuestSwap(float actual_fov_v_deg, bool have_pitch, float actual_pitch_deg) {
  std::lock_guard<std::mutex> lock(g_state_mutex);
  RenderState st = g_tick_state;
  if (actual_fov_v_deg > 1.f && actual_fov_v_deg < 179.f) st.fov_v = actual_fov_v_deg;
  // The game pitch is head pitch minus the recline; declare it back in head
  // terms so the world is rotated with the user rather than swimming.
  if (have_pitch && st.immersive && std::fabs(actual_pitch_deg) <= 90.f) {
    st.pitch = actual_pitch_deg + static_cast<float>(REXCVAR_GET(ge_vr_recline));
  }
  g_swap_queue.push_back(st);
  while (g_swap_queue.size() > 8) g_swap_queue.pop_front();  // never let it drift
}

void RequestEyeShot(int eye, const std::string& path) {
  std::lock_guard<std::mutex> lock(g_eyeshot_mutex);
  g_eyeshot_eye = eye;
  g_eyeshot_path = path;
}

void RequestEyePair(const std::string& left_path, const std::string& right_path) {
  std::lock_guard<std::mutex> lock(g_eyeshot_mutex);
  g_eyeshot_eye = 0;
  g_eyeshot_path = left_path;
  g_eyeshot_pair_right = right_path;
}

void StartIfEnabled() {
  static std::atomic<bool> started{false};
  if (!REXCVAR_GET(ge_vr_enable)) return;
  bool expected = false;
  if (!started.compare_exchange_strong(expected, true)) return;
  rex::graphics::SetHostSwapCallback(&OnHostSwap);
  rex::graphics::SetStereoClipXProvider(&StereoClipX);
  rex::graphics::SetStereoHudShrinkProvider([] {
    const float s = static_cast<float>(REXCVAR_GET(ge_vr_hud_scale));
    return std::fmax(0.f, std::fmin(0.9f, 1.f - s));
  });
  // Desktop testing without a headset: run the frame-sharing producer (and the
  // depth probe in it) without waiting for a VR session.
  if (REXCVAR_GET(ge_vr_replay_test) && rex::ui::vulkan::IsExternalImageSharingSupported()) {
    rex::ui::vulkan::SetGuestOutputRefreshedCallback(&OnGuestOutputRefreshed);
  }
  std::thread([] {
    // Supervisor: whenever the session ends (headset slept and the runtime
    // stopped it, WiVRn restarted, a lost session, or ge_vr_restart), build a
    // fresh one. Frame sharing re-imports on its own; the game-side producer
    // and its exported images are unaffected.
    // Failed setups back off from 2 s up to 30 s and are logged on the first
    // failure and then every tenth, so a missing runtime doesn't flood the log.
    int failures = 0;
    for (;;) {
      bool ran;
      {
        VrOutput out;
        ran = out.Run(failures % 10 == 0);
      }
      int delay_s = 2;
      if (ran) {
        failures = 0;
        REXLOG_INFO("GEVR: session ended; rebuilding it");
      } else {
        ++failures;
        delay_s = std::min(30, 2 << std::min(failures - 1, 4));
      }
      std::this_thread::sleep_for(std::chrono::seconds(delay_s));
    }
  }).detach();
}

}  // namespace ge::vr
