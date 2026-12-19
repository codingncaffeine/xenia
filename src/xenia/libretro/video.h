/**
 ******************************************************************************
 * Xenia for Emutastic : Xbox 360 libretro core built on Xenia Canary         *
 ******************************************************************************
 * Copyright 2026 The Xenia for Emutastic authors. All rights reserved.       *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_LIBRETRO_VIDEO_H_
#define XENIA_LIBRETRO_VIDEO_H_

#include <functional>
#include <memory>

#include "libretro/libretro.h"

namespace xe {
namespace ui {
namespace vulkan {
class VulkanPresenter;
class VulkanProvider;
}  // namespace vulkan
}  // namespace ui
}  // namespace xe

namespace xe {
namespace libretro {

// The picture through the frontend's Vulkan (PLAN D5, D6). The frontend makes
// the instance; the device is made through our negotiation callbacks with
// Xenia's own device selection, and Xenia renders on the frontend's queue.
// Each new guest frame is copied into a small ring of core-owned images that
// are handed to the frontend with set_image.
namespace video {

struct Callbacks {
  retro_environment_t environment = nullptr;
  retro_video_refresh_t refresh = nullptr;
  retro_log_printf_t log = nullptr;
  // The frontend's device is ready (context_reset) or going
  // (context_destroy).
  std::function<void()> on_context_reset;
  std::function<void()> on_context_destroy;
};

// At retro_load_game: asks the frontend for Vulkan hardware rendering and
// offers the negotiation interface. False if the frontend has no Vulkan.
bool Offer(const Callbacks& callbacks);

// The provider made on the frontend's device in create_device2, for the
// session's graphics system; null without one. With the frontend's queue
// lock set on it, so Xenia and the frontend never use the queue at once.
std::unique_ptr<ui::vulkan::VulkanProvider> TakeProvider();

// Whether the frontend's device is ready to draw on.
bool Ready();

// One retro_run's picture: waits a little for a new guest frame (up to the
// frame period, aligning the frontend's frames with the guest's), then hands
// the newest one over, or repeats the last.
void Frame(ui::vulkan::VulkanPresenter* presenter, double fps);

// Waits for the GPU and frees the core's images. Before the session goes,
// and before the frontend's device does.
void Release();

// Forgets the frontend's interface (context_destroy, unload).
void Reset();

}  // namespace video
}  // namespace libretro
}  // namespace xe

#endif  // XENIA_LIBRETRO_VIDEO_H_
