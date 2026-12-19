/**
 ******************************************************************************
 * Xenia for Emutastic : Xbox 360 libretro core built on Xenia Canary         *
 ******************************************************************************
 * Copyright 2026 The Xenia for Emutastic authors. All rights reserved.       *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_LIBRETRO_HOST_HW_VULKAN_H_
#define XENIA_LIBRETRO_HOST_HW_VULKAN_H_

#include <cstdint>
#include <string>
#include <vector>

#include "libretro/libretro.h"

// The frontend side of the libretro Vulkan hardware-render interface, as
// Emutastic for Linux implements it (native/wlpresent/wl_hwvk.c): the core
// makes its device on our instance through create_device2 (our wrapper adds
// the external memory and semaphore extensions), hands each frame over as an
// image in GENERAL layout, and we copy it on the GPU into an image of ours.
// set_image's semaphores are ignored, the queue is shared under one plain
// lock, and there are two sync indices with one fence each.
namespace hw_vulkan {

// SET_HW_RENDER / SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE from the core.
bool OnSetHwRender(retro_hw_render_callback* callback);
bool OnSetNegotiation(const void* interface);
// GET_HW_RENDER_INTERFACE.
bool GetInterface(const void** out);

// Whether the core asked for Vulkan during this load.
bool Requested();
// After retro_load_game: the instance and the core's device, then
// context_reset. `validate` turns on the validation layer.
bool Create(bool validate, std::string& error);
// A frame the core handed over (video_cb with RETRO_HW_FRAME_BUFFER_VALID).
// With `read_back` the frame is copied to `rgba` (tightly packed RGBA8).
bool Frame(unsigned width, unsigned height, bool read_back,
           std::vector<uint8_t>& rgba);
// After retro_unload_game: context_destroy, then the device and instance,
// in Emutastic's order.
void Destroy();
// Validation layer errors so far.
uint64_t ValidationErrors();

}  // namespace hw_vulkan

#endif  // XENIA_LIBRETRO_HOST_HW_VULKAN_H_
