/**
 ******************************************************************************
 * Xenia for Emutastic : Xbox 360 libretro core built on Xenia Canary         *
 ******************************************************************************
 * Copyright 2026 The Xenia for Emutastic authors. All rights reserved.       *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/libretro/content.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <thread>

#include "libretro/libretro.h"
#include "xenia/base/logging.h"
#include "xenia/base/platform.h"
#include "xenia/base/string.h"
#include "xenia/emulator.h"
#include "xenia/gpu/null/null_graphics_system.h"
#include "xenia/xbox.h"
#if XE_ARCH_AMD64
#include "xenia/base/platform_amd64.h"
#elif XE_ARCH_ARM64
#include "xenia/base/platform_arm64.h"
#endif

namespace xe {
namespace libretro {
namespace content {

namespace {

std::mutex lock;
Emulator* running = nullptr;
std::filesystem::path running_root;
std::unique_ptr<Emulator> idle;
std::filesystem::path idle_root;

bool SameFolder(const std::filesystem::path& a,
                const std::filesystem::path& b) {
  std::error_code ec;
  if (std::filesystem::equivalent(a, b, ec)) {
    return true;
  }
  return std::filesystem::absolute(a).lexically_normal() ==
         std::filesystem::absolute(b).lexically_normal();
}

// An emulator with no picture, no sound and no pads: enough of the console
// for Xenia's installer, which needs its kernel's content manager.
std::unique_ptr<Emulator> MakeIdle(const std::filesystem::path& root,
                                   std::string& error) {
#if XE_ARCH_AMD64
  amd64::InitFeatureFlags();
#elif XE_ARCH_ARM64
  arm64::InitFeatureFlags();
#endif
  auto emulator = std::make_unique<Emulator>("", root, root / "content",
                                             root / "cache_host");
  const X_STATUS result = emulator->Setup(
      nullptr, nullptr, true, false, nullptr,
      []() -> std::unique_ptr<gpu::GraphicsSystem> {
        return std::make_unique<gpu::null::NullGraphicsSystem>();
      },
      nullptr);
  if (XFAILED(result)) {
    error = fmt::format("the installer could not start ({:08X})", result);
    return nullptr;
  }
  return emulator;
}

void Copy(const std::string& text, char* out, size_t size) {
  if (!out || !size) {
    return;
  }
  const size_t n = std::min(text.size(), size - 1);
  std::memcpy(out, text.data(), n);
  out[n] = '\0';
}

}  // namespace

std::mutex& Lock() { return lock; }

void SetRunning(Emulator* emulator, const std::filesystem::path& root) {
  running = emulator;
  running_root = emulator ? root : std::filesystem::path();
}

void CloseIdle() {
  if (idle) {
    XELOGI("Xenia for Emutastic: closing the installer");
    idle.reset();
    idle_root.clear();
  }
}

}  // namespace content
}  // namespace libretro
}  // namespace xe

using xe::X_STATUS;
using xe::libretro::content::Copy;

// How far an install has got: bytes copied of the package's total. Called on
// the installing thread about ten times a second, and once at the end.
typedef void (*xfe_progress_t)(uint64_t done, uint64_t total, void* user);

// Installs one add-on package file (DLC, a title update, a saved game or a
// profile: any STFS or SVOD package) with Xenia's installer, into the content
// folder of `storage_root` (the core's <saves>/xbox360). While a game runs
// from that folder it goes into the game's emulator, which tells the game new
// content arrived; else into an installing emulator, kept for the next call
// until xfe_content_close. Blocks until the package is in. Returns 0 on
// success, with the installed path (UTF-8) in `installed`; else Xenia's
// status code with the reason in `message`. Safe from any thread; installs
// wait for each other, and a game starting or ending waits for an install.
extern "C" RETRO_API uint32_t
xfe_content_install(const char* storage_root, const char* package_path,
                    xfe_progress_t progress, void* user, char* installed,
                    size_t installed_size, char* message, size_t message_size) {
  namespace content = xe::libretro::content;
  Copy("", installed, installed_size);
  Copy("", message, message_size);
  if (!storage_root || !*storage_root || !package_path || !*package_path) {
    Copy("no storage folder or package given", message, message_size);
    return X_STATUS_INVALID_PARAMETER;
  }
  const std::filesystem::path root(
      reinterpret_cast<const char8_t*>(storage_root));
  const std::filesystem::path package(
      reinterpret_cast<const char8_t*>(package_path));
  std::error_code ec;
  if (!std::filesystem::is_regular_file(package, ec)) {
    Copy("the package is not a file", message, message_size);
    return X_STATUS_NO_SUCH_FILE;
  }

  std::lock_guard<std::mutex> guard(content::Lock());
  xe::Emulator* emulator = nullptr;
  if (content::running) {
    if (!content::SameFolder(content::running_root, root)) {
      Copy("a game is running from another storage folder", message,
           message_size);
      return X_STATUS_ACCESS_DENIED;
    }
    emulator = content::running;
  } else {
    if (content::idle && !content::SameFolder(content::idle_root, root)) {
      content::CloseIdle();
    }
    if (!content::idle) {
      std::string error;
      content::idle = content::MakeIdle(root, error);
      if (!content::idle) {
        Copy(error, message, message_size);
        return X_STATUS_UNSUCCESSFUL;
      }
      content::idle_root = root;
      XELOGI("Xenia for Emutastic: the installer started");
    }
    emulator = content::idle.get();
  }

  xe::Emulator::ContentInstallEntry entry(package);
  X_STATUS result = emulator->ProcessContentPackageHeader(package, entry);
  if (XFAILED(result)) {
    Copy(entry.installation_error_message_.empty()
             ? std::string("not an Xbox 360 package")
             : entry.installation_error_message_,
         message, message_size);
    return result;
  }
  const uint64_t total = entry.content_size_;
  XELOGI("Xenia for Emutastic: installing {} ({} bytes) into {}",
         xe::path_to_utf8(package), total,
         xe::path_to_utf8(entry.data_installation_path_));

  // Xenia's installer copies on this thread's behalf; the caller hears how
  // far it has got.
  // A package already there is replaced; one that was not, and is left half
  // copied by a failed install, is removed again.
  const std::filesystem::path target =
      entry.data_installation_path_ / entry.filename_;
  const bool existed = std::filesystem::exists(target, ec);
  bool finished = false;
  std::mutex finished_mutex;
  std::condition_variable finished_wake;
  std::thread worker([&] {
    result = emulator->InstallContentPackage(package, entry);
    std::lock_guard<std::mutex> done(finished_mutex);
    finished = true;
    finished_wake.notify_all();
  });
  {
    std::unique_lock<std::mutex> wait(finished_mutex);
    while (!finished_wake.wait_for(wait, std::chrono::milliseconds(100),
                                   [&] { return finished; })) {
      if (progress) {
        wait.unlock();
        progress(std::min(entry.currently_installed_size_, total), total, user);
        wait.lock();
      }
    }
  }
  worker.join();
  if (XFAILED(result) && !existed) {
    std::filesystem::remove_all(target, ec);
    std::filesystem::path data = target;
    data += ".data";
    std::filesystem::remove_all(data, ec);
  }
  if (XFAILED(result)) {
    Copy(entry.installation_error_message_.empty()
             ? fmt::format("the install failed ({:08X})", result)
             : entry.installation_error_message_,
         message, message_size);
    XELOGE("Xenia for Emutastic: install failed: {}",
           entry.installation_error_message_);
    return result;
  }
  if (progress) {
    progress(total, total, user);
  }
  Copy(xe::path_to_utf8(target), installed, installed_size);
  return X_STATUS_SUCCESS;
}

// Ends the installing emulator (it holds the guest's address space and a few
// threads). Frontends call it when they are done installing; the next game
// also ends it.
extern "C" RETRO_API void xfe_content_close() {
  std::lock_guard<std::mutex> guard(xe::libretro::content::Lock());
  xe::libretro::content::CloseIdle();
}
