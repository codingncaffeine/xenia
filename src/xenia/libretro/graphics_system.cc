/**
 ******************************************************************************
 * Xenia for Emutastic : Xbox 360 libretro core built on Xenia Canary         *
 ******************************************************************************
 * Copyright 2026 The Xenia for Emutastic authors. All rights reserved.       *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/libretro/graphics_system.h"

#include <utility>

#include "xenia/ui/vulkan/vulkan_provider.h"
#include "xenia/xbox.h"

namespace xe {
namespace libretro {

LibretroGraphicsSystem::LibretroGraphicsSystem(
    std::unique_ptr<ui::vulkan::VulkanProvider> provider)
    : pending_provider_(std::move(provider)) {}

LibretroGraphicsSystem::~LibretroGraphicsSystem() = default;

X_STATUS LibretroGraphicsSystem::Setup(cpu::Processor* processor,
                                       kernel::KernelState* kernel_state,
                                       ui::WindowedAppContext* app_context,
                                       bool) {
  if (!pending_provider_) {
    return X_STATUS_UNSUCCESSFUL;
  }
  provider_ = std::move(pending_provider_);
  // With presentation: the presenter keeps the guest output for the core.
  // There is no app context, so it is made on this thread.
  return gpu::GraphicsSystem::Setup(processor, kernel_state, app_context, true);
}

}  // namespace libretro
}  // namespace xe
