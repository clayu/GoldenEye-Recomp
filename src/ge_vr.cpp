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

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <thread>
#include <vector>

#define XR_USE_GRAPHICS_API_VULKAN
#include <vulkan/vulkan.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <rex/cvar.h>
#include <rex/graphics/graphics_system.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/ui/presenter.h>

REXCVAR_DEFINE_BOOL(ge_vr_enable, false, "VR", "Output to an OpenXR headset (restart required)");
REXCVAR_DEFINE_DOUBLE(ge_vr_screen_distance, 2.0, "VR",
                      "Virtual screen distance in metres (screen mode)");
REXCVAR_DEFINE_DOUBLE(ge_vr_screen_width, 2.4, "VR", "Virtual screen width in metres (screen mode)");

namespace ge::vr {
namespace {

// --- Vulkan entry points, loaded at runtime from libvulkan.so.1 --------------
// The SDK builds with its own Vulkan loading setup, so this module resolves
// everything it uses itself instead of relying on linked prototypes.
PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr_ = nullptr;
#define GE_VK_FUNCS(X)                       \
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
  X(vkResetFences)
#define GE_DECL(name) PFN_##name name##_ = nullptr;
GE_VK_FUNCS(GE_DECL)
GE_VK_DEVICE_FUNCS(GE_DECL)
#undef GE_DECL

bool LoadVulkanLoader() {
  void* lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
  if (!lib) return false;
  vkGetInstanceProcAddr_ =
      reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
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
  void Run() {
    if (!LoadVulkanLoader()) {
      REXLOG_ERROR("GEVR: libvulkan.so.1 not found");
      return;
    }
    if (!InitXr() || !InitVulkan() || !InitSession()) {
      REXLOG_ERROR("GEVR: initialisation failed; VR output disabled");
      return;
    }
    REXLOG_INFO("GEVR: OpenXR session created ({})", runtime_name_);
    Loop();
  }

 private:
  // ---------------------------------------------------------------- OpenXR --
  bool InitXr() {
    const char* exts[] = {XR_KHR_VULKAN_ENABLE2_EXTENSION_NAME};
    XrInstanceCreateInfo ici{XR_TYPE_INSTANCE_CREATE_INFO};
    std::strncpy(ici.applicationInfo.applicationName, "GoldenEye Recomp VR",
                 XR_MAX_APPLICATION_NAME_SIZE - 1);
    ici.applicationInfo.applicationVersion = 1;
    std::strncpy(ici.applicationInfo.engineName, "rexglue", XR_MAX_ENGINE_NAME_SIZE - 1);
    ici.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    ici.enabledExtensionCount = 1;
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
    app.apiVersion = VK_API_VERSION_1_1;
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
    return true;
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
  bool UploadGuestImage(Swapchain& sc) {
    auto* ks = rex::system::kernel_state();
    auto* rt = ks ? ks->emulator() : nullptr;
    auto* gs = rt ? static_cast<rex::graphics::GraphicsSystem*>(rt->graphics_system()) : nullptr;
    auto* pr = gs ? gs->presenter() : nullptr;
    if (!pr || !pr->CaptureGuestOutput(image_) || !image_.width || !image_.height) {
      return false;
    }
    if (!EnsureSwapchain(sc, image_.width, image_.height)) return false;
    const VkDeviceSize size = VkDeviceSize(image_.width) * image_.height * 4;
    if (!EnsureStaging(size)) return false;

    // Tightly pack rows (the capture may be padded to its stride) and force
    // alpha opaque.
    auto* dst = static_cast<uint8_t*>(staging_ptr_);
    for (uint32_t y = 0; y < image_.height; ++y) {
      const uint8_t* src = image_.data.data() + size_t(y) * image_.stride;
      uint8_t* row = dst + size_t(y) * image_.width * 4;
      std::memcpy(row, src, size_t(image_.width) * 4);
      for (uint32_t x = 0; x < image_.width; ++x) row[x * 4 + 3] = 0xFF;
    }
    const bool bgra = swap_format_ == VK_FORMAT_B8G8R8A8_SRGB;
    if (bgra) {
      for (VkDeviceSize i = 0; i < size; i += 4) std::swap(dst[i], dst[i + 2]);
    }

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
    have_image_ = true;
    return true;
  }

  // ------------------------------------------------------------------ Loop --
  void HandleEvents(bool& exit) {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(instance_, &ev) == XR_SUCCESS) {
      if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
        auto* sc = reinterpret_cast<XrEventDataSessionStateChanged*>(&ev);
        state_ = sc->state;
        REXLOG_INFO("GEVR: session state {}", static_cast<int>(state_));
        if (state_ == XR_SESSION_STATE_READY) {
          XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
          bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
          if (XR_SUCCEEDED(xrBeginSession(session_, &bi))) running_ = true;
        } else if (state_ == XR_SESSION_STATE_STOPPING) {
          xrEndSession(session_);
          running_ = false;
        } else if (state_ == XR_SESSION_STATE_EXITING ||
                   state_ == XR_SESSION_STATE_LOSS_PENDING) {
          exit = true;
        }
      } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
        exit = true;
      }
      ev = {XR_TYPE_EVENT_DATA_BUFFER};
    }
  }

  void Loop() {
    bool exit = false;
    while (!exit) {
      HandleEvents(exit);
      if (!running_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        continue;
      }
      XrFrameWaitInfo fwi{XR_TYPE_FRAME_WAIT_INFO};
      XrFrameState fs{XR_TYPE_FRAME_STATE};
      if (XR_FAILED(xrWaitFrame(session_, &fwi, &fs))) continue;
      XrFrameBeginInfo fbi{XR_TYPE_FRAME_BEGIN_INFO};
      xrBeginFrame(session_, &fbi);

      std::vector<XrCompositionLayerBaseHeader*> layers;
      XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
      if (fs.shouldRender) {
        UploadGuestImage(screen_);
        if (have_image_) {
          const float w = static_cast<float>(REXCVAR_GET(ge_vr_screen_width));
          quad.space = local_space_;
          quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
          quad.subImage.swapchain = screen_.handle;
          quad.subImage.imageRect = {{0, 0},
                                     {int32_t(screen_.width), int32_t(screen_.height)}};
          quad.pose.orientation.w = 1.0f;
          quad.pose.position.z = -static_cast<float>(REXCVAR_GET(ge_vr_screen_distance));
          quad.size = {w, w * float(screen_.height) / float(screen_.width)};
          layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&quad));
        }
      }
      XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
      fei.displayTime = fs.predictedDisplayTime;
      fei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
      fei.layerCount = static_cast<uint32_t>(layers.size());
      fei.layers = layers.data();
      xrEndFrame(session_, &fei);
    }
    REXLOG_INFO("GEVR: session ended");
  }

  // OpenXR
  XrInstance instance_ = XR_NULL_HANDLE;
  XrSystemId system_ = XR_NULL_SYSTEM_ID;
  XrSession session_ = XR_NULL_HANDLE;
  XrSpace local_space_ = XR_NULL_HANDLE;
  XrSessionState state_ = XR_SESSION_STATE_UNKNOWN;
  bool running_ = false;
  int64_t swap_format_ = 0;
  Swapchain screen_;
  std::string runtime_name_;
  PFN_xrGetVulkanGraphicsRequirements2KHR xrGetVulkanGraphicsRequirements2KHR_ = nullptr;
  PFN_xrCreateVulkanInstanceKHR xrCreateVulkanInstanceKHR_ = nullptr;
  PFN_xrGetVulkanGraphicsDevice2KHR xrGetVulkanGraphicsDevice2KHR_ = nullptr;
  PFN_xrCreateVulkanDeviceKHR xrCreateVulkanDeviceKHR_ = nullptr;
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
};

}  // namespace

void StartIfEnabled() {
  static std::atomic<bool> started{false};
  if (!REXCVAR_GET(ge_vr_enable)) return;
  bool expected = false;
  if (!started.compare_exchange_strong(expected, true)) return;
  std::thread([] {
    VrOutput out;
    out.Run();
  }).detach();
}

}  // namespace ge::vr
