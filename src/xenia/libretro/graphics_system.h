/**
 ******************************************************************************
 * Xenia for Emutastic : Xbox 360 libretro core built on Xenia Canary         *
 ******************************************************************************
 * Copyright 2026 The Xenia for Emutastic authors. All rights reserved.       *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_LIBRETRO_GRAPHICS_SYSTEM_H_
#define XENIA_LIBRETRO_GRAPHICS_SYSTEM_H_

#include <memory>

#include "xenia/gpu/vulkan/vulkan_graphics_system.h"

namespace xe {
namespace ui {
namespace vulkan {
class VulkanProvider;
}  // namespace vulkan
}  // namespace ui
}  // namespace xe

namespace xe {
namespace libretro {

// Xenia's Vulkan GPU on the frontend's device: the provider comes from the
// core's device negotiation instead of a device of Xenia's own, and the
// presenter is made without a window, for the core to take the guest output
// from.
class LibretroGraphicsSystem final : public gpu::vulkan::VulkanGraphicsSystem {
 public:
  explicit LibretroGraphicsSystem(
      std::unique_ptr<ui::vulkan::VulkanProvider> provider);
  ~LibretroGraphicsSystem() override;

  X_STATUS Setup(cpu::Processor* processor, kernel::KernelState* kernel_state,
                 ui::WindowedAppContext* app_context,
                 bool with_presentation) override;

 private:
  std::unique_ptr<ui::vulkan::VulkanProvider> pending_provider_;
};

}  // namespace libretro
}  // namespace xe

#endif  // XENIA_LIBRETRO_GRAPHICS_SYSTEM_H_
