/**
 ******************************************************************************
 * Xenia for Emutastic : Xbox 360 libretro core built on Xenia Canary         *
 ******************************************************************************
 * Copyright 2026 The Xenia for Emutastic authors. All rights reserved.       *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/libretro/host/hw_vulkan.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "libretro/libretro_vulkan.h"

namespace hw_vulkan {

namespace {

#define HOST_INSTANCE_FUNCTIONS(X)        \
  X(vkDestroyInstance)                    \
  X(vkGetPhysicalDeviceProperties)        \
  X(vkGetPhysicalDeviceMemoryProperties)  \
  X(vkCreateDevice)                       \
  X(vkGetDeviceProcAddr)                  \
  X(vkEnumerateDeviceExtensionProperties) \
  X(vkCreateDebugUtilsMessengerEXT)       \
  X(vkDestroyDebugUtilsMessengerEXT)
#define HOST_DEVICE_FUNCTIONS(X)   \
  X(vkDestroyDevice)               \
  X(vkCreateCommandPool)           \
  X(vkDestroyCommandPool)          \
  X(vkAllocateCommandBuffers)      \
  X(vkBeginCommandBuffer)          \
  X(vkEndCommandBuffer)            \
  X(vkResetCommandBuffer)          \
  X(vkCmdPipelineBarrier)          \
  X(vkCmdBlitImage)                \
  X(vkCmdCopyImageToBuffer)        \
  X(vkQueueSubmit)                 \
  X(vkQueueWaitIdle)               \
  X(vkCreateFence)                 \
  X(vkDestroyFence)                \
  X(vkWaitForFences)               \
  X(vkResetFences)                 \
  X(vkCreateImage)                 \
  X(vkDestroyImage)                \
  X(vkGetImageMemoryRequirements)  \
  X(vkAllocateMemory)              \
  X(vkFreeMemory)                  \
  X(vkBindImageMemory)             \
  X(vkCreateBuffer)                \
  X(vkDestroyBuffer)               \
  X(vkGetBufferMemoryRequirements) \
  X(vkBindBufferMemory)            \
  X(vkMapMemory)                   \
  X(vkUnmapMemory)

constexpr unsigned kSyncIndices = 2;
const char* const kExternalExtensions[] = {"VK_KHR_external_memory_fd",
                                           "VK_KHR_external_semaphore_fd"};

struct Vk {
#if defined(_WIN32)
  HMODULE lib = nullptr;
#else
  void* lib = nullptr;
#endif
  PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
  PFN_vkCreateInstance vkCreateInstance = nullptr;
#define HOST_DECLARE(name) PFN_##name name = nullptr;
  HOST_INSTANCE_FUNCTIONS(HOST_DECLARE)
  HOST_DEVICE_FUNCTIONS(HOST_DECLARE)
#undef HOST_DECLARE
};

Vk vk;
bool requested = false;
retro_hw_render_callback callback = {};
const retro_hw_render_context_negotiation_interface_vulkan* negotiation =
    nullptr;
VkInstance instance = VK_NULL_HANDLE;
VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
VkPhysicalDevice gpu = VK_NULL_HANDLE;
VkDevice device = VK_NULL_HANDLE;
VkQueue queue = VK_NULL_HANDLE;
uint32_t family = 0;
std::mutex queue_lock;
retro_hw_render_interface_vulkan iface = {};
VkFence sync_fences[kSyncIndices] = {};
bool sync_pending[kSyncIndices] = {};
unsigned sync_index = 0;
VkImage handed = VK_NULL_HANDLE;
VkCommandPool pool = VK_NULL_HANDLE;
VkCommandBuffer frame_cb = VK_NULL_HANDLE;
VkFence frame_fence = VK_NULL_HANDLE;
bool frame_pending = false;
// Our copy of the frame, as Emutastic's slot.
VkImage copy = VK_NULL_HANDLE;
VkDeviceMemory copy_memory = VK_NULL_HANDLE;
unsigned copy_w = 0, copy_h = 0;
bool copy_written = false;
VkBuffer readback = VK_NULL_HANDLE;
VkDeviceMemory readback_memory = VK_NULL_HANDLE;
VkDeviceSize readback_size = 0;
void* readback_map = nullptr;
VkPhysicalDeviceMemoryProperties memory_properties = {};
std::atomic<uint64_t> validation_errors{0};

void Lock(void*) { queue_lock.lock(); }
void Unlock(void*) { queue_lock.unlock(); }
void SetImage(void*, const retro_vulkan_image* image, uint32_t,
              const VkSemaphore*, uint32_t) {
  handed = image ? image->create_info.image : VK_NULL_HANDLE;
}
uint32_t GetSyncIndex(void*) { return sync_index; }
uint32_t GetSyncIndexMask(void*) { return (1u << kSyncIndices) - 1; }
void SetCommandBuffers(void*, uint32_t, const VkCommandBuffer*) {}
void WaitIndex(unsigned i) {
  if (!sync_pending[i]) {
    return;
  }
  vk.vkWaitForFences(device, 1, &sync_fences[i], VK_TRUE, UINT64_MAX);
  vk.vkResetFences(device, 1, &sync_fences[i]);
  sync_pending[i] = false;
}
void WaitSyncIndex(void*) { WaitIndex(sync_index); }
void SetSignalSemaphore(void*, VkSemaphore) {}

void Submit(const VkSubmitInfo* info, VkFence fence) {
  std::lock_guard<std::mutex> lock(queue_lock);
  vk.vkQueueSubmit(queue, info ? 1 : 0, info, fence);
}

bool HasExtension(VkPhysicalDevice physical_device, const char* name) {
  uint32_t count = 0;
  vk.vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &count,
                                          nullptr);
  std::vector<VkExtensionProperties> properties(count);
  vk.vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &count,
                                          properties.data());
  for (const VkExtensionProperties& p : properties) {
    if (std::strcmp(p.extensionName, name) == 0) {
      return true;
    }
  }
  return false;
}

// Emutastic's wrapper: the core's extensions plus external memory and
// semaphores (for its GL import), where the GPU has them.
VkDevice CreateDeviceWrapper(VkPhysicalDevice physical_device, void*,
                             const VkDeviceCreateInfo* info) {
  std::vector<const char*> extensions(
      info->ppEnabledExtensionNames,
      info->ppEnabledExtensionNames + info->enabledExtensionCount);
  for (const char* name : kExternalExtensions) {
    bool have = false;
    for (const char* e : extensions) {
      have |= std::strcmp(e, name) == 0;
    }
    if (!have && HasExtension(physical_device, name)) {
      extensions.push_back(name);
    }
  }
  VkDeviceCreateInfo with = *info;
  with.enabledExtensionCount = uint32_t(extensions.size());
  with.ppEnabledExtensionNames = extensions.data();
  VkDevice made = VK_NULL_HANDLE;
  if (vk.vkCreateDevice(physical_device, &with, nullptr, &made) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  return made;
}

VKAPI_ATTR VkBool32 VKAPI_CALL
OnValidation(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
             VkDebugUtilsMessageTypeFlagsEXT,
             const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
  if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
    ++validation_errors;
    std::fprintf(stderr, "vulkan validation error: %s\n", data->pMessage);
  }
  return VK_FALSE;
}

uint32_t MemoryType(uint32_t bits, VkMemoryPropertyFlags flags) {
  for (uint32_t i = 0; i < memory_properties.memoryTypeCount; ++i) {
    if ((bits & (1u << i)) &&
        (memory_properties.memoryTypes[i].propertyFlags & flags) == flags) {
      return i;
    }
  }
  return UINT32_MAX;
}

void DestroyCopy() {
  if (copy) {
    vk.vkDestroyImage(device, copy, nullptr);
  }
  if (copy_memory) {
    vk.vkFreeMemory(device, copy_memory, nullptr);
  }
  copy = VK_NULL_HANDLE;
  copy_memory = VK_NULL_HANDLE;
  copy_w = copy_h = 0;
  copy_written = false;
}

bool MakeCopy(unsigned w, unsigned h) {
  VkImageCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  info.imageType = VK_IMAGE_TYPE_2D;
  info.format = VK_FORMAT_R8G8B8A8_UNORM;
  info.extent = {w, h, 1};
  info.mipLevels = 1;
  info.arrayLayers = 1;
  info.samples = VK_SAMPLE_COUNT_1_BIT;
  info.tiling = VK_IMAGE_TILING_OPTIMAL;
  info.usage =
      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (vk.vkCreateImage(device, &info, nullptr, &copy) != VK_SUCCESS) {
    return false;
  }
  VkMemoryRequirements req;
  vk.vkGetImageMemoryRequirements(device, copy, &req);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  mai.allocationSize = req.size;
  mai.memoryTypeIndex =
      MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (mai.memoryTypeIndex == UINT32_MAX ||
      vk.vkAllocateMemory(device, &mai, nullptr, &copy_memory) != VK_SUCCESS) {
    DestroyCopy();
    return false;
  }
  vk.vkBindImageMemory(device, copy, copy_memory, 0);
  copy_w = w;
  copy_h = h;
  return true;
}

bool EnsureReadback(VkDeviceSize size) {
  if (readback_size >= size) {
    return true;
  }
  if (readback) {
    vk.vkUnmapMemory(device, readback_memory);
    vk.vkDestroyBuffer(device, readback, nullptr);
    vk.vkFreeMemory(device, readback_memory, nullptr);
    readback = VK_NULL_HANDLE;
    readback_memory = VK_NULL_HANDLE;
    readback_size = 0;
  }
  VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  info.size = size;
  info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  if (vk.vkCreateBuffer(device, &info, nullptr, &readback) != VK_SUCCESS) {
    return false;
  }
  VkMemoryRequirements req;
  vk.vkGetBufferMemoryRequirements(device, readback, &req);
  VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  mai.allocationSize = req.size;
  mai.memoryTypeIndex =
      MemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  if (mai.memoryTypeIndex == UINT32_MAX ||
      vk.vkAllocateMemory(device, &mai, nullptr, &readback_memory) !=
          VK_SUCCESS) {
    return false;
  }
  vk.vkBindBufferMemory(device, readback, readback_memory, 0);
  vk.vkMapMemory(device, readback_memory, 0, VK_WHOLE_SIZE, 0, &readback_map);
  readback_size = size;
  return true;
}

bool LoadLoader(std::string& error) {
  if (vk.lib) {
    return true;
  }
#if defined(_WIN32)
  vk.lib = LoadLibraryA("vulkan-1.dll");
  if (vk.lib) {
    vk.vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        GetProcAddress(vk.lib, "vkGetInstanceProcAddr"));
  }
#else
  vk.lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
  if (vk.lib) {
    vk.vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        dlsym(vk.lib, "vkGetInstanceProcAddr"));
  }
#endif
  if (!vk.vkGetInstanceProcAddr) {
    error = "no Vulkan loader";
    return false;
  }
  vk.vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(
      vk.vkGetInstanceProcAddr(nullptr, "vkCreateInstance"));
  return vk.vkCreateInstance != nullptr;
}

}  // namespace

bool OnSetHwRender(retro_hw_render_callback* cb) {
  if (cb->context_type != RETRO_HW_CONTEXT_VULKAN) {
    return false;
  }
  callback = *cb;
  requested = true;
  return true;
}

bool OnSetNegotiation(const void* interface) {
  auto* n = static_cast<const retro_hw_render_context_negotiation_interface*>(
      interface);
  if (!n || n->interface_type !=
                RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN) {
    return false;
  }
  negotiation =
      static_cast<const retro_hw_render_context_negotiation_interface_vulkan*>(
          interface);
  return true;
}

bool GetInterface(const void** out) {
  if (!device) {
    return false;
  }
  *out = &iface;
  return true;
}

bool Requested() { return requested; }

bool Create(bool validate, std::string& error) {
  if (!LoadLoader(error)) {
    return false;
  }
  VkApplicationInfo fallback = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
  fallback.pApplicationName = "xfe-retro-host";
  fallback.apiVersion = VK_API_VERSION_1_1;
  const VkApplicationInfo* app =
      negotiation && negotiation->get_application_info
          ? negotiation->get_application_info()
          : nullptr;
  VkApplicationInfo use = app ? *app : fallback;
  if (use.apiVersion < VK_API_VERSION_1_1) {
    use.apiVersion = VK_API_VERSION_1_1;  // as Emutastic raises it
  }
  VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
  ici.pApplicationInfo = &use;
  const char* layer = "VK_LAYER_KHRONOS_validation";
  const char* debug_utils = "VK_EXT_debug_utils";
  if (validate) {
    ici.enabledLayerCount = 1;
    ici.ppEnabledLayerNames = &layer;
    ici.enabledExtensionCount = 1;
    ici.ppEnabledExtensionNames = &debug_utils;
  }
  if (vk.vkCreateInstance(&ici, nullptr, &instance) != VK_SUCCESS) {
    error = validate ? "vkCreateInstance failed (is the validation layer "
                       "installed?)"
                     : "vkCreateInstance failed";
    return false;
  }
#define HOST_LOAD_INSTANCE(name) \
  vk.name =                      \
      reinterpret_cast<PFN_##name>(vk.vkGetInstanceProcAddr(instance, #name));
  HOST_INSTANCE_FUNCTIONS(HOST_LOAD_INSTANCE)
#undef HOST_LOAD_INSTANCE
  if (validate && vk.vkCreateDebugUtilsMessengerEXT) {
    VkDebugUtilsMessengerCreateInfoEXT mci = {
        VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    mci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
                          VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
    mci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                      VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
    mci.pfnUserCallback = OnValidation;
    vk.vkCreateDebugUtilsMessengerEXT(instance, &mci, nullptr, &messenger);
  }
  retro_vulkan_context context = {};
  bool ok = false;
  if (negotiation && negotiation->interface_version >= 2 &&
      negotiation->create_device2) {
    ok = negotiation->create_device2(&context, instance, VK_NULL_HANDLE,
                                     VK_NULL_HANDLE, vk.vkGetInstanceProcAddr,
                                     CreateDeviceWrapper, nullptr);
  }
  if (!ok) {
    error = "the core made no device through create_device2";
    return false;
  }
  gpu = context.gpu;
  device = context.device;
  queue = context.queue;
  family = context.queue_family_index;
#define HOST_LOAD_DEVICE(name) \
  vk.name = reinterpret_cast<PFN_##name>(vk.vkGetDeviceProcAddr(device, #name));
  HOST_DEVICE_FUNCTIONS(HOST_LOAD_DEVICE)
#undef HOST_LOAD_DEVICE
  vk.vkGetPhysicalDeviceMemoryProperties(gpu, &memory_properties);
  VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pci.queueFamilyIndex = family;
  vk.vkCreateCommandPool(device, &pci, nullptr, &pool);
  VkCommandBufferAllocateInfo cai = {
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cai.commandPool = pool;
  cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cai.commandBufferCount = 1;
  vk.vkAllocateCommandBuffers(device, &cai, &frame_cb);
  VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  vk.vkCreateFence(device, &fci, nullptr, &frame_fence);
  for (VkFence& fence : sync_fences) {
    vk.vkCreateFence(device, &fci, nullptr, &fence);
  }
  iface = {};
  iface.interface_type = RETRO_HW_RENDER_INTERFACE_VULKAN;
  iface.interface_version = RETRO_HW_RENDER_INTERFACE_VULKAN_VERSION;
  iface.handle = &iface;
  iface.instance = instance;
  iface.gpu = gpu;
  iface.device = device;
  iface.get_device_proc_addr = vk.vkGetDeviceProcAddr;
  iface.get_instance_proc_addr = vk.vkGetInstanceProcAddr;
  iface.queue = queue;
  iface.queue_index = family;
  iface.set_image = SetImage;
  iface.get_sync_index = GetSyncIndex;
  iface.get_sync_index_mask = GetSyncIndexMask;
  iface.set_command_buffers = SetCommandBuffers;
  iface.wait_sync_index = WaitSyncIndex;
  iface.lock_queue = Lock;
  iface.unlock_queue = Unlock;
  iface.set_signal_semaphore = SetSignalSemaphore;
  VkPhysicalDeviceProperties properties;
  vk.vkGetPhysicalDeviceProperties(gpu, &properties);
  std::printf("vulkan: device %s, queue family %u\n", properties.deviceName,
              family);
  if (callback.context_reset) {
    callback.context_reset();
  }
  return true;
}

bool Frame(unsigned w, unsigned h, bool read_back, std::vector<uint8_t>& rgba) {
  if (!device || !handed || !w || !h) {
    return false;
  }
  if (frame_pending) {
    vk.vkWaitForFences(device, 1, &frame_fence, VK_TRUE, UINT64_MAX);
    vk.vkResetFences(device, 1, &frame_fence);
    frame_pending = false;
  }
  if (copy && (copy_w != w || copy_h != h)) {
    DestroyCopy();
  }
  if (!copy && !MakeCopy(w, h)) {
    return false;
  }
  const VkDeviceSize bytes = VkDeviceSize(w) * h * 4;
  if (read_back && !EnsureReadback(bytes)) {
    read_back = false;
  }
  vk.vkResetCommandBuffer(frame_cb, 0);
  VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vk.vkBeginCommandBuffer(frame_cb, &bi);
  // Emutastic's barriers: our image to TRANSFER_DST, the core's GENERAL image
  // made readable after whatever wrote it.
  VkImageMemoryBarrier b[2] = {};
  b[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  b[0].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  b[0].oldLayout = copy_written ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
                                : VK_IMAGE_LAYOUT_UNDEFINED;
  b[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  b[0].srcQueueFamilyIndex = b[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b[0].image = copy;
  b[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  b[1] = b[0];
  b[1].srcAccessMask =
      VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
  b[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  b[1].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
  b[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
  b[1].image = handed;
  vk.vkCmdPipelineBarrier(frame_cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                          nullptr, 2, b);
  VkImageBlit blit = {};
  blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  blit.dstSubresource = blit.srcSubresource;
  blit.srcOffsets[1] = {int32_t(w), int32_t(h), 1};
  blit.dstOffsets[1] = blit.srcOffsets[1];
  vk.vkCmdBlitImage(frame_cb, handed, VK_IMAGE_LAYOUT_GENERAL, copy,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                    VK_FILTER_NEAREST);
  VkImageMemoryBarrier out = b[0];
  out.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  out.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  out.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  out.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  vk.vkCmdPipelineBarrier(frame_cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                          nullptr, 1, &out);
  if (read_back) {
    VkBufferImageCopy region = {};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {w, h, 1};
    vk.vkCmdCopyImageToBuffer(frame_cb, copy,
                              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1,
                              &region);
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vk.vkCmdPipelineBarrier(frame_cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr,
                            0, nullptr);
  }
  vk.vkEndCommandBuffer(frame_cb);
  VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
  si.commandBufferCount = 1;
  si.pCommandBuffers = &frame_cb;
  Submit(&si, frame_fence);
  frame_pending = true;
  copy_written = true;
  // The core's sync index is done once everything before it is (Emutastic:
  // an empty submission with the index's fence), then the next index.
  WaitIndex(sync_index);
  Submit(nullptr, sync_fences[sync_index]);
  sync_pending[sync_index] = true;
  sync_index = (sync_index + 1) % kSyncIndices;
  if (read_back) {
    vk.vkWaitForFences(device, 1, &frame_fence, VK_TRUE, UINT64_MAX);
    vk.vkResetFences(device, 1, &frame_fence);
    frame_pending = false;
    const auto* p = static_cast<const uint8_t*>(readback_map);
    rgba.assign(p, p + bytes);
  }
  return true;
}

void Destroy() {
  if (device) {
    {
      std::lock_guard<std::mutex> lock(queue_lock);
      vk.vkQueueWaitIdle(queue);
    }
    if (callback.context_destroy) {
      callback.context_destroy();
    }
    if (negotiation && negotiation->destroy_device) {
      negotiation->destroy_device();
    }
    DestroyCopy();
    if (readback) {
      vk.vkUnmapMemory(device, readback_memory);
      vk.vkDestroyBuffer(device, readback, nullptr);
      vk.vkFreeMemory(device, readback_memory, nullptr);
    }
    readback = VK_NULL_HANDLE;
    readback_memory = VK_NULL_HANDLE;
    readback_size = 0;
    readback_map = nullptr;
    for (VkFence& fence : sync_fences) {
      vk.vkDestroyFence(device, fence, nullptr);
      fence = VK_NULL_HANDLE;
    }
    vk.vkDestroyFence(device, frame_fence, nullptr);
    vk.vkDestroyCommandPool(device, pool, nullptr);
    vk.vkDestroyDevice(device, nullptr);  // the frontend's, whoever made it
  }
  if (messenger) {
    vk.vkDestroyDebugUtilsMessengerEXT(instance, messenger, nullptr);
  }
  if (instance) {
    vk.vkDestroyInstance(instance, nullptr);
  }
  messenger = VK_NULL_HANDLE;
  instance = VK_NULL_HANDLE;
  device = VK_NULL_HANDLE;
  gpu = VK_NULL_HANDLE;
  queue = VK_NULL_HANDLE;
  pool = VK_NULL_HANDLE;
  frame_cb = VK_NULL_HANDLE;
  frame_fence = VK_NULL_HANDLE;
  frame_pending = false;
  handed = VK_NULL_HANDLE;
  sync_index = 0;
  for (bool& pending : sync_pending) {
    pending = false;
  }
  requested = false;
  negotiation = nullptr;
  callback = {};
}

uint64_t ValidationErrors() { return validation_errors.load(); }

}  // namespace hw_vulkan
