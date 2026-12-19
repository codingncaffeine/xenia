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

#include "xenia/apu/nop/nop_audio_system.h"
#include "xenia/base/logging.h"
#include "xenia/emulator.h"
#include "xenia/gpu/null/null_graphics_system.h"
#include "xenia/hid/nop/nop_hid.h"
#include "xenia/vfs/devices/host_path_device.h"
#include "xenia/vfs/virtual_file_system.h"
#include "xenia/xbox.h"

namespace xe {
namespace libretro {

namespace {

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

std::unique_ptr<Session> Session::Start(const SessionPaths& paths,
                                        const std::filesystem::path& game,
                                        std::string& error) {
  std::unique_ptr<Session> session(new Session());
  session->emulator_ = std::make_unique<Emulator>(
      "", paths.storage_root, paths.content_root, paths.cache_root);
  Emulator& emulator = *session->emulator_;

  X_STATUS result = emulator.Setup(
      nullptr, nullptr, true, false,
      [](cpu::Processor* processor) -> std::unique_ptr<apu::AudioSystem> {
        return std::make_unique<apu::nop::NopAudioSystem>(processor);
      },
      []() -> std::unique_ptr<gpu::GraphicsSystem> {
        return std::make_unique<gpu::null::NullGraphicsSystem>();
      },
      [](ui::Window* window) {
        std::vector<std::unique_ptr<hid::InputDriver>> drivers;
        drivers.emplace_back(hid::nop::Create(window, 0));
        return drivers;
      });
  if (XFAILED(result)) {
    error = fmt::format("the emulator failed to set up ({:08X})", result);
    XELOGE("Xenia for Emutastic: {}", error);
    xe::FlushLog();
    return nullptr;
  }
  MountCaches(emulator);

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
