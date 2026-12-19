/**
 ******************************************************************************
 * Xenia for Emutastic : Xbox 360 libretro core built on Xenia Canary         *
 ******************************************************************************
 * Copyright 2026 The Xenia for Emutastic authors. All rights reserved.       *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/libretro/session.h"

#include <utility>
#include <vector>

#include "xenia/base/logging.h"
#include "xenia/emulator.h"
#include "xenia/gpu/graphics_system.h"
#include "xenia/gpu/null/null_graphics_system.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xam/profile_manager.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/libretro/audio.h"
#include "xenia/libretro/graphics_system.h"
#include "xenia/libretro/input.h"
#include "xenia/ui/vulkan/vulkan_presenter.h"
#include "xenia/ui/vulkan/vulkan_provider.h"
#include "xenia/vfs/devices/host_path_device.h"
#include "xenia/vfs/virtual_file_system.h"
#include "xenia/xbox.h"

namespace xe {
namespace libretro {

namespace {

constexpr char kDefaultGamertag[] = "Player";

// The cache partitions games write to, mounted as the standalone app does
// with its default settings. Order matters: cache0 and cache1 before cache,
// as the file system matches the shortest prefix first.
void MountCaches(Emulator& emulator) {
  struct Mount {
    const char* device;
    const char* folder;
    const char* link;
  };
  static const Mount kMounts[] = {
      {"\\CACHE0", "cache0", "cache0:"},
      {"\\CACHE1", "cache1", "cache1:"},
      {"\\CACHE", "cache", "cache:"},
  };
  vfs::VirtualFileSystem* fs = emulator.file_system();
  for (const Mount& mount : kMounts) {
    auto device = std::make_unique<vfs::HostPathDevice>(
        mount.device, emulator.storage_root() / mount.folder, false);
    if (!device->Initialize()) {
      XELOGE("Unable to scan {} path", mount.folder);
      continue;
    }
    if (!fs->RegisterDevice(std::move(device))) {
      XELOGE("Unable to register {} path", mount.folder);
      continue;
    }
    fs->RegisterSymbolicLink(mount.link, mount.device);
  }
}

// Player 1's profile, signed in before the game starts, as the standalone app
// does with a profile chosen to log in on boot. Games that need a signed-in
// player (most do for saves, some to leave their title screen) would
// otherwise ask Xenia's sign-in dialog, which has no window here. The first
// session makes the profile; it lives in the content folder from then on.
void SignInPlayerOne(Emulator& emulator) {
  kernel::xam::ProfileManager* profiles =
      emulator.kernel_state()->xam_state()->profile_manager();
  if (!profiles->GetAccountCount()) {
    if (!profiles->CreateProfile(kDefaultGamertag, false)) {
      XELOGE("Xenia for Emutastic: could not make a profile");
      return;
    }
    XELOGI("Xenia for Emutastic: made the profile \"{}\"", kDefaultGamertag);
  }
  if (profiles->GetProfile(uint8_t(0))) {
    return;
  }
  const auto* accounts = profiles->GetAccounts();
  if (!accounts || accounts->empty()) {
    return;
  }
  // The lowest XUID: the same profile every time when there are several.
  const uint64_t xuid = accounts->begin()->first;
  profiles->Login(xuid, 0);
  XELOGI("Xenia for Emutastic: signed in profile {:016X} as player 1", xuid);
}

}  // namespace

Session::~Session() {
  if (!emulator_) {
    return;
  }
  if (emulator_->is_title_open()) {
    XELOGI("Xenia for Emutastic: terminating the title");
    emulator_->TerminateTitle();
  }
  XELOGI("Xenia for Emutastic: destroying the emulator");
  emulator_.reset();
  XELOGI("Xenia for Emutastic: emulator destroyed");
}

ui::vulkan::VulkanPresenter* Session::presenter() const {
  if (!emulator_ || !has_vulkan_ || !emulator_->graphics_system()) {
    return nullptr;
  }
  return static_cast<ui::vulkan::VulkanPresenter*>(
      emulator_->graphics_system()->presenter());
}

std::unique_ptr<Session> Session::Start(
    const SessionPaths& paths, const std::filesystem::path& game,
    std::unique_ptr<ui::vulkan::VulkanProvider> provider, std::string& error) {
  std::unique_ptr<Session> session(new Session());
  session->emulator_ = std::make_unique<Emulator>(
      "", paths.storage_root, paths.content_root, paths.cache_root);
  Emulator& emulator = *session->emulator_;
  session->has_vulkan_ = provider != nullptr;
  // The factory runs once, inside Setup.
  auto* pending_provider = &provider;

  X_STATUS result = emulator.Setup(
      nullptr, nullptr, true, session->has_vulkan_,
      [](cpu::Processor* processor) -> std::unique_ptr<apu::AudioSystem> {
        return audio::CreateSystem(processor);
      },
      [pending_provider]() -> std::unique_ptr<gpu::GraphicsSystem> {
        if (*pending_provider) {
          return std::make_unique<LibretroGraphicsSystem>(
              std::move(*pending_provider));
        }
        return std::make_unique<gpu::null::NullGraphicsSystem>();
      },
      [](ui::Window* window) {
        std::vector<std::unique_ptr<hid::InputDriver>> drivers;
        drivers.emplace_back(input::CreateDriver(window, 0));
        return drivers;
      });
  if (XFAILED(result)) {
    error = fmt::format("the emulator failed to set up ({:08X})", result);
    XELOGE("Xenia for Emutastic: {}", error);
    xe::FlushLog();
    return nullptr;
  }
  MountCaches(emulator);
  SignInPlayerOne(emulator);

  result = emulator.LaunchPath(game);
  if (XFAILED(result)) {
    error = fmt::format("the game failed to launch ({:08X})", result);
    // Logged before the teardown, so the reason survives whatever happens
    // in it.
    XELOGE("Xenia for Emutastic: {}", error);
    xe::FlushLog();
    return nullptr;
  }
  return session;
}

}  // namespace libretro
}  // namespace xe
