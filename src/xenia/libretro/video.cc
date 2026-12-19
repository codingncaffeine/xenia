/**
 ******************************************************************************
 * Xenia for Emutastic : Xbox 360 libretro core built on Xenia Canary         *
 ******************************************************************************
 * Copyright 2026 The Xenia for Emutastic authors. All rights reserved.       *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/libretro/video.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <utility>
#include <vector>

#include "xenia/base/logging.h"
#include "xenia/ui/vulkan/vulkan_api.h"
#include "xenia/ui/vulkan/vulkan_device.h"
#include "xenia/ui/vulkan/vulkan_instance.h"
#include "xenia/ui/vulkan/vulkan_presenter.h"
#include "xenia/ui/vulkan/vulkan_provider.h"
// After vulkan_api.h, which sets up vulkan.h for the platform.
#include "libretro/libretro_vulkan.h"

namespace xe {
namespace libretro {
namespace video {

namespace {

using ui::vulkan::VulkanDevice;
using ui::vulkan::VulkanInstance;
using ui::vulkan::VulkanPresenter;
using ui::vulkan::VulkanProvider;

// The images handed to the frontend: the frontend copies from them into its
// own, so they stay in GENERAL. BGRA8: a frontend that reads a frame back to
// the CPU as XRGB8888 rows can take it as it is (older Emutastic for Linux
// builds read it that way whatever the format).
constexpr VkFormat kHandOverFormat = VK_FORMAT_B8G8R8A8_UNORM;
constexpr uint32_t kMaxSyncIndices = 4;

#define XFE_VK_FUNCTIONS(X)              \
  X(vkGetPhysicalDeviceMemoryProperties) \
  X(vkQueueSubmit)                       \
  X(vkQueueWaitIdle)                     \
  X(vkCreateCommandPool)                 \
  X(vkDestroyCommandPool)                \
  X(vkAllocateCommandBuffers)            \
  X(vkResetCommandBuffer)                \
  X(vkBeginCommandBuffer)                \
  X(vkEndCommandBuffer)                  \
  X(vkCmdPipelineBarrier)                \
  X(vkCmdBlitImage)                      \
  X(vkCreateImage)                       \
  X(vkDestroyImage)                      \
  X(vkGetImageMemoryRequirements)        \
  X(vkAllocateMemory)                    \
  X(vkFreeMemory)                        \
  X(vkBindImageMemory)                   \
  X(vkCreateImageView)                   \
  X(vkDestroyImageView)

struct Functions {
#define XFE_DECLARE(name) PFN_##name name = nullptr;
  XFE_VK_FUNCTIONS(XFE_DECLARE)
#undef XFE_DECLARE
};

struct Slot {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkExtent2D extent = {};
  bool written = false;  // in GENERAL since its first copy
  VkCommandBuffer command_buffer = VK_NULL_HANDLE;
  // The guest output image this slot's copy read, until the copy is done.
  std::shared_ptr<const void> source;
  retro_vulkan_image retro_image = {};
};

struct State {
  Callbacks callbacks;
  retro_hw_render_callback hw_render = {};
  retro_hw_render_context_negotiation_interface_vulkan negotiation = {};
  VkApplicationInfo application_info = {};

  // Made in create_device2, taken by the session.
  std::unique_ptr<VulkanProvider> provider;
  // The device's graphics queue family (Xenia uses its queue 0).
  uint32_t queue_family = UINT32_MAX;
  VkPhysicalDevice physical_device = VK_NULL_HANDLE;

  const retro_hw_render_interface_vulkan* iface = nullptr;
  Functions fn;
  VkPhysicalDeviceMemoryProperties memory_properties = {};
  VkCommandPool command_pool = VK_NULL_HANDLE;
  std::array<Slot, kMaxSyncIndices> slots;
  uint32_t sync_indices = 0;

  uint64_t refresh_count = 0;
  std::chrono::steady_clock::time_point last_new_frame;
  bool handed_any = false;
  unsigned width = 0, height = 0;
  uint32_t aspect_x = 0, aspect_y = 0;
};

State state;

void Log(retro_log_level level, const char* text) {
  if (state.callbacks.log) {
    state.callbacks.log(level, "[Xenia] %s\n", text);
  }
}

const VkApplicationInfo* GetApplicationInfo() {
  return &state.application_info;
}

// The provider on the frontend's instance, with the device made by `create`.
bool MakeDevice(retro_vulkan_context* context, VkInstance instance,
                VkPhysicalDevice gpu,
                PFN_vkGetInstanceProcAddr get_instance_proc_addr,
                const VulkanDevice::CreateDeviceFunction& create) {
  state.provider.reset();
  std::unique_ptr<VulkanInstance> vulkan_instance =
      VulkanInstance::CreateFromExternal(instance, get_instance_proc_addr,
                                         state.application_info.apiVersion);
  if (!vulkan_instance) {
    return false;
  }
  if (gpu != VK_NULL_HANDLE) {
    // Emutastic leaves the choice to the core; a frontend that chose a GPU
    // still gets Xenia's choice, which is logged.
    XELOGW("Xenia for Emutastic: the frontend asked for a GPU; Xenia chooses");
  }
  std::unique_ptr<VulkanProvider> provider = VulkanProvider::CreateOnInstance(
      std::move(vulkan_instance), true, true, false, &create);
  if (!provider) {
    Log(RETRO_LOG_ERROR, "Vulkan: no device Xenia can use");
    return false;
  }
  const VulkanDevice* device = provider->vulkan_device();
  const uint32_t family = device->queue_family_graphics_compute();
  context->gpu = device->physical_device();
  context->device = device->device();
  context->queue_family_index = family;
  context->queue = device->queue_families()[family].queues[0]->queue;
  // The graphics queue presents on every desktop driver.
  context->presentation_queue = context->queue;
  context->presentation_queue_family_index = family;
  state.queue_family = family;
  state.physical_device = device->physical_device();
  XELOGI("Xenia for Emutastic: Vulkan device {}",
         device->properties().deviceName);
  state.provider = std::move(provider);
  return true;
}

bool CreateDevice2(retro_vulkan_context* context, VkInstance instance,
                   VkPhysicalDevice gpu, VkSurfaceKHR,
                   PFN_vkGetInstanceProcAddr get_instance_proc_addr,
                   retro_vulkan_create_device_wrapper_t create_device_wrapper,
                   void* opaque) {
  return MakeDevice(
      context, instance, gpu, get_instance_proc_addr,
      [&](VkPhysicalDevice physical_device, const VkDeviceCreateInfo& info) {
        return create_device_wrapper(physical_device, opaque, &info);
      });
}

// Version 1: the frontend's required extensions and layers go in with
// Xenia's.
bool CreateDevice(retro_vulkan_context* context, VkInstance instance,
                  VkPhysicalDevice gpu, VkSurfaceKHR,
                  PFN_vkGetInstanceProcAddr get_instance_proc_addr,
                  const char** required_extensions,
                  unsigned required_extension_count,
                  const char** required_layers, unsigned required_layer_count,
                  const VkPhysicalDeviceFeatures*) {
  auto create_device = reinterpret_cast<PFN_vkCreateDevice>(
      get_instance_proc_addr(instance, "vkCreateDevice"));
  if (!create_device) {
    return false;
  }
  return MakeDevice(
      context, instance, gpu, get_instance_proc_addr,
      [&](VkPhysicalDevice physical_device, const VkDeviceCreateInfo& info) {
        std::vector<const char*> extensions(
            info.ppEnabledExtensionNames,
            info.ppEnabledExtensionNames + info.enabledExtensionCount);
        for (unsigned i = 0; i < required_extension_count; ++i) {
          if (std::none_of(
                  extensions.begin(), extensions.end(), [&](const char* name) {
                    return std::strcmp(name, required_extensions[i]) == 0;
                  })) {
            extensions.push_back(required_extensions[i]);
          }
        }
        VkDeviceCreateInfo with = info;
        with.enabledExtensionCount = uint32_t(extensions.size());
        with.ppEnabledExtensionNames = extensions.data();
        with.enabledLayerCount = required_layer_count;
        with.ppEnabledLayerNames = required_layers;
        VkDevice device = VK_NULL_HANDLE;
        if (create_device(physical_device, &with, nullptr, &device) !=
            VK_SUCCESS) {
          return VkDevice(VK_NULL_HANDLE);
        }
        return device;
      });
}

// The frontend destroys the device next: nothing of ours may be left on it.
void DestroyDevice() {
  Release();
  state.provider.reset();
}

void ContextReset() {
  state.iface = nullptr;
  const retro_hw_render_interface_vulkan* iface = nullptr;
  if (!state.callbacks.environment(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE,
                                   &iface) ||
      !iface || iface->interface_type != RETRO_HW_RENDER_INTERFACE_VULKAN ||
      !iface->set_image || !iface->lock_queue || !iface->unlock_queue) {
    Log(RETRO_LOG_ERROR, "Vulkan: the frontend gave no Vulkan interface");
    return;
  }
  if (state.provider &&
      iface->device != state.provider->vulkan_device()->device()) {
    // The frontend made the device without our negotiation: Xenia can't use
    // it (its features and queues are unknown).
    Log(RETRO_LOG_ERROR,
        "Vulkan: the frontend's device was not made through the core");
    state.provider.reset();
  }
  if (!state.provider) {
    Log(RETRO_LOG_ERROR, "Vulkan: no device made through the core");
    return;
  }
  Functions& fn = state.fn;
  bool loaded = true;
#define XFE_LOAD(name)                                                    \
  loaded &=                                                               \
      (fn.name = reinterpret_cast<PFN_##name>(                            \
           std::strcmp(#name, "vkGetPhysicalDeviceMemoryProperties") == 0 \
               ? iface->get_instance_proc_addr(iface->instance, #name)    \
               : iface->get_device_proc_addr(iface->device, #name))) !=   \
      nullptr;
  XFE_VK_FUNCTIONS(XFE_LOAD)
#undef XFE_LOAD
  if (!loaded) {
    Log(RETRO_LOG_ERROR, "Vulkan: missing device functions");
    return;
  }
  fn.vkGetPhysicalDeviceMemoryProperties(iface->gpu, &state.memory_properties);
  VkCommandPoolCreateInfo pool_info = {
      VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pool_info.queueFamilyIndex = iface->queue_index;
  if (fn.vkCreateCommandPool(iface->device, &pool_info, nullptr,
                             &state.command_pool) != VK_SUCCESS) {
    Log(RETRO_LOG_ERROR, "Vulkan: no command pool");
    return;
  }
  const uint32_t mask = iface->get_sync_index_mask
                            ? iface->get_sync_index_mask(iface->handle)
                            : 1;
  state.sync_indices = 0;
  while (state.sync_indices < kMaxSyncIndices &&
         (mask >> state.sync_indices) & 1) {
    ++state.sync_indices;
  }
  state.sync_indices = std::max(state.sync_indices, uint32_t(1));
  VkCommandBufferAllocateInfo allocate_info = {
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  allocate_info.commandPool = state.command_pool;
  allocate_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  allocate_info.commandBufferCount = 1;
  for (uint32_t i = 0; i < state.sync_indices; ++i) {
    if (fn.vkAllocateCommandBuffers(iface->device, &allocate_info,
                                    &state.slots[i].command_buffer) !=
        VK_SUCCESS) {
      Log(RETRO_LOG_ERROR, "Vulkan: no command buffer");
      return;
    }
  }
  // Xenia's own use of the queue takes the frontend's lock from now on.
  VulkanDevice::ExternalQueueLock lock;
  lock.lock = iface->lock_queue;
  lock.unlock = iface->unlock_queue;
  lock.handle = iface->handle;
  state.provider->vulkan_device()->SetExternalQueueLock(state.queue_family, 0,
                                                        lock);
  state.iface = iface;
  state.refresh_count = 0;
  state.handed_any = false;
  state.last_new_frame = std::chrono::steady_clock::now();
  if (state.callbacks.on_context_reset) {
    state.callbacks.on_context_reset();
  }
}

void ContextDestroy() {
  // The core's images first: they keep guest output images alive, which need
  // Xenia's device (the session's) to be destroyed.
  Release();
  if (state.callbacks.on_context_destroy) {
    state.callbacks.on_context_destroy();
  }
  state.provider.reset();
  Reset();
}

uint32_t MemoryType(uint32_t bits, VkMemoryPropertyFlags flags) {
  for (uint32_t i = 0; i < state.memory_properties.memoryTypeCount; ++i) {
    if ((bits & (uint32_t(1) << i)) &&
        (state.memory_properties.memoryTypes[i].propertyFlags & flags) ==
            flags) {
      return i;
    }
  }
  return UINT32_MAX;
}

void DestroySlotImage(Slot& slot) {
  const VkDevice device = state.iface->device;
  if (slot.view) {
    state.fn.vkDestroyImageView(device, slot.view, nullptr);
  }
  if (slot.image) {
    state.fn.vkDestroyImage(device, slot.image, nullptr);
  }
  if (slot.memory) {
    state.fn.vkFreeMemory(device, slot.memory, nullptr);
  }
  slot.view = VK_NULL_HANDLE;
  slot.image = VK_NULL_HANDLE;
  slot.memory = VK_NULL_HANDLE;
  slot.extent = {};
  slot.written = false;
}

bool MakeSlotImage(Slot& slot, VkExtent2D extent) {
  const VkDevice device = state.iface->device;
  VkImageCreateInfo image_info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  image_info.imageType = VK_IMAGE_TYPE_2D;
  image_info.format = kHandOverFormat;
  image_info.extent = {extent.width, extent.height, 1};
  image_info.mipLevels = 1;
  image_info.arrayLayers = 1;
  image_info.samples = VK_SAMPLE_COUNT_1_BIT;
  image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  image_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                     VK_IMAGE_USAGE_SAMPLED_BIT;
  image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (state.fn.vkCreateImage(device, &image_info, nullptr, &slot.image) !=
      VK_SUCCESS) {
    return false;
  }
  VkMemoryRequirements requirements;
  state.fn.vkGetImageMemoryRequirements(device, slot.image, &requirements);
  VkMemoryAllocateInfo allocate_info = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
  allocate_info.allocationSize = requirements.size;
  allocate_info.memoryTypeIndex = MemoryType(
      requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (allocate_info.memoryTypeIndex == UINT32_MAX ||
      state.fn.vkAllocateMemory(device, &allocate_info, nullptr,
                                &slot.memory) != VK_SUCCESS ||
      state.fn.vkBindImageMemory(device, slot.image, slot.memory, 0) !=
          VK_SUCCESS) {
    DestroySlotImage(slot);
    return false;
  }
  VkImageViewCreateInfo view_info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  view_info.image = slot.image;
  view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view_info.format = kHandOverFormat;
  view_info.components = {
      VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
      VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
  view_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  if (state.fn.vkCreateImageView(device, &view_info, nullptr, &slot.view) !=
      VK_SUCCESS) {
    DestroySlotImage(slot);
    return false;
  }
  slot.extent = extent;
  slot.retro_image = {};
  slot.retro_image.image_view = slot.view;
  slot.retro_image.image_layout = VK_IMAGE_LAYOUT_GENERAL;
  slot.retro_image.create_info = view_info;
  return true;
}

VkImageMemoryBarrier ImageBarrier(VkImage image, VkAccessFlags src_access,
                                  VkAccessFlags dst_access,
                                  VkImageLayout old_layout,
                                  VkImageLayout new_layout) {
  VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  barrier.srcAccessMask = src_access;
  barrier.dstAccessMask = dst_access;
  barrier.oldLayout = old_layout;
  barrier.newLayout = new_layout;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = image;
  barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  return barrier;
}

// The guest output into `slot` on the frontend's queue (queue 0 of Xenia's
// graphics family: the frame's refresh is earlier in submission order).
bool CopyGuestOutput(Slot& slot,
                     const VulkanPresenter::GuestOutputForHost& guest) {
  const Functions& fn = state.fn;
  VkCommandBuffer cb = slot.command_buffer;
  fn.vkResetCommandBuffer(cb, 0);
  VkCommandBufferBeginInfo begin_info = {
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (fn.vkBeginCommandBuffer(cb, &begin_info) != VK_SUCCESS) {
    return false;
  }
  std::array<VkImageMemoryBarrier, 2> before = {
      ImageBarrier(guest.image, VulkanPresenter::kGuestOutputInternalAccessMask,
                   VK_ACCESS_TRANSFER_READ_BIT,
                   VulkanPresenter::kGuestOutputInternalLayout,
                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL),
      // Last read by the frontend's copy, which has completed (the sync
      // index was waited for).
      ImageBarrier(
          slot.image, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
          slot.written ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_UNDEFINED,
          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL)};
  fn.vkCmdPipelineBarrier(cb,
                          VulkanPresenter::kGuestOutputInternalStageMask |
                              VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                          nullptr, uint32_t(before.size()), before.data());
  // 10 bits per channel to 8 (and the channel order), at the same size.
  VkImageBlit blit = {};
  blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  blit.dstSubresource = blit.srcSubresource;
  blit.srcOffsets[1] = {int32_t(guest.extent.width),
                        int32_t(guest.extent.height), 1};
  blit.dstOffsets[1] = blit.srcOffsets[1];
  fn.vkCmdBlitImage(cb, guest.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    slot.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                    VK_FILTER_NEAREST);
  // The guest output back as the presenter keeps it; the slot to GENERAL for
  // the frontend.
  VkImageMemoryBarrier guest_after = ImageBarrier(
      guest.image, 0, VulkanPresenter::kGuestOutputInternalAccessMask,
      VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
      VulkanPresenter::kGuestOutputInternalLayout);
  fn.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VulkanPresenter::kGuestOutputInternalStageMask, 0, 0,
                          nullptr, 0, nullptr, 1, &guest_after);
  VkImageMemoryBarrier slot_after = ImageBarrier(
      slot.image, VK_ACCESS_TRANSFER_WRITE_BIT,
      VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
  fn.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                          nullptr, 1, &slot_after);
  if (fn.vkEndCommandBuffer(cb) != VK_SUCCESS) {
    return false;
  }
  VkSubmitInfo submit_info = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
  submit_info.commandBufferCount = 1;
  submit_info.pCommandBuffers = &cb;
  state.iface->lock_queue(state.iface->handle);
  const VkResult result =
      fn.vkQueueSubmit(state.iface->queue, 1, &submit_info, VK_NULL_HANDLE);
  state.iface->unlock_queue(state.iface->handle);
  if (result != VK_SUCCESS) {
    return false;
  }
  slot.written = true;
  slot.source = guest.keep_alive;
  return true;
}

void UpdateGeometry(unsigned width, unsigned height, uint32_t aspect_x,
                    uint32_t aspect_y) {
  if (width == state.width && height == state.height &&
      aspect_x == state.aspect_x && aspect_y == state.aspect_y) {
    return;
  }
  state.width = width;
  state.height = height;
  state.aspect_x = aspect_x;
  state.aspect_y = aspect_y;
  retro_game_geometry geometry = {};
  geometry.base_width = width;
  geometry.base_height = height;
  geometry.aspect_ratio =
      aspect_x && aspect_y ? float(aspect_x) / float(aspect_y) : 16.0f / 9.0f;
  state.callbacks.environment(RETRO_ENVIRONMENT_SET_GEOMETRY, &geometry);
  XELOGI("Xenia for Emutastic: picture {}x{}, display {}:{}", width, height,
         aspect_x, aspect_y);
}

void Repeat() {
  state.callbacks.refresh(nullptr, state.width, state.height, 0);
}

}  // namespace

bool Offer(const Callbacks& callbacks) {
  state.callbacks = callbacks;
  state.application_info = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
  state.application_info.pApplicationName = "Xenia for Emutastic";
  state.application_info.applicationVersion = 1;
  state.application_info.pEngineName = "Xenia";
  state.application_info.apiVersion = VulkanDevice::kHighestUsedApiMinorVersion;

  state.hw_render = {};
  state.hw_render.context_type = RETRO_HW_CONTEXT_VULKAN;
  state.hw_render.version_major =
      VK_API_VERSION_MAJOR(VulkanDevice::kHighestUsedApiMinorVersion);
  state.hw_render.version_minor =
      VK_API_VERSION_MINOR(VulkanDevice::kHighestUsedApiMinorVersion);
  state.hw_render.context_reset = ContextReset;
  state.hw_render.context_destroy = ContextDestroy;
  if (!callbacks.environment(RETRO_ENVIRONMENT_SET_HW_RENDER,
                             &state.hw_render)) {
    return false;
  }
  state.negotiation = {};
  state.negotiation.interface_type =
      RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN;
  state.negotiation.interface_version =
      RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN_VERSION;
  state.negotiation.get_application_info = GetApplicationInfo;
  state.negotiation.create_device = CreateDevice;
  state.negotiation.destroy_device = DestroyDevice;
  state.negotiation.create_instance = nullptr;
  state.negotiation.create_device2 = CreateDevice2;
  if (!callbacks.environment(
          RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE,
          &state.negotiation)) {
    // Without it the frontend makes a device Xenia can't use.
    Log(RETRO_LOG_ERROR, "Vulkan: the frontend has no context negotiation");
    return false;
  }
  return true;
}

std::unique_ptr<VulkanProvider> TakeProvider() {
  return std::move(state.provider);
}

bool Ready() { return state.iface != nullptr; }

void Frame(VulkanPresenter* presenter, double fps) {
  if (!state.iface || !presenter) {
    Repeat();
    return;
  }
  using clock = std::chrono::steady_clock;
  const auto period = std::chrono::duration_cast<clock::duration>(
      std::chrono::duration<double>(1.0 / (fps > 0 ? fps : 60.0)));
  // Wait for the next guest frame for up to a frame, but no longer than one
  // and a half frames after the last one: a 30 fps game shows each frame
  // twice instead of stalling the frontend.
  const clock::time_point now = clock::now();
  const clock::time_point deadline =
      std::min(now + period, state.last_new_frame + period + period / 2);
  const uint64_t refresh_count =
      presenter->WaitForGuestOutputRefreshCount(state.refresh_count, deadline);
  if (refresh_count == state.refresh_count) {
    Repeat();
    return;
  }
  state.refresh_count = refresh_count;
  state.last_new_frame = clock::now();
  VulkanPresenter::GuestOutputForHost guest;
  if (!presenter->AcquireGuestOutputForHost(guest)) {
    Repeat();
    return;
  }
  const retro_hw_render_interface_vulkan* iface = state.iface;
  const uint32_t index =
      iface->get_sync_index(iface->handle) % state.sync_indices;
  // The slot's last frame has been copied by the frontend after this.
  iface->wait_sync_index(iface->handle);
  Slot& slot = state.slots[index];
  slot.source.reset();
  if (slot.image && (slot.extent.width != guest.extent.width ||
                     slot.extent.height != guest.extent.height)) {
    DestroySlotImage(slot);
  }
  if (!slot.image && !MakeSlotImage(slot, guest.extent)) {
    Log(RETRO_LOG_ERROR, "Vulkan: could not make the picture's image");
    Repeat();
    return;
  }
  if (!CopyGuestOutput(slot, guest)) {
    Log(RETRO_LOG_ERROR, "Vulkan: could not copy the picture");
    Repeat();
    return;
  }
  UpdateGeometry(guest.extent.width, guest.extent.height,
                 guest.display_aspect_ratio_x, guest.display_aspect_ratio_y);
  iface->set_image(iface->handle, &slot.retro_image, 0, nullptr,
                   VK_QUEUE_FAMILY_IGNORED);
  state.callbacks.refresh(RETRO_HW_FRAME_BUFFER_VALID, guest.extent.width,
                          guest.extent.height, 0);
  state.handed_any = true;
}

void Release() {
  if (!state.iface) {
    return;
  }
  const retro_hw_render_interface_vulkan* iface = state.iface;
  iface->lock_queue(iface->handle);
  state.fn.vkQueueWaitIdle(iface->queue);
  iface->unlock_queue(iface->handle);
  for (Slot& slot : state.slots) {
    slot.source.reset();
    DestroySlotImage(slot);
    slot.command_buffer = VK_NULL_HANDLE;
  }
  if (state.command_pool) {
    state.fn.vkDestroyCommandPool(iface->device, state.command_pool, nullptr);
    state.command_pool = VK_NULL_HANDLE;
  }
}

void Reset() {
  state.iface = nullptr;
  state.width = state.height = 0;
  state.aspect_x = state.aspect_y = 0;
}

}  // namespace video
}  // namespace libretro
}  // namespace xe
