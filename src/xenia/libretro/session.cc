/**
 ******************************************************************************
 * Xenia for Emutastic : Xbox 360 libretro core built on Xenia Canary         *
 ******************************************************************************
 * Copyright 2026 The Xenia for Emutastic authors. All rights reserved.       *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/libretro/session.h"

#include <algorithm>
#include <cctype>
#include <utility>
#include <vector>

#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/string_util.h"
#include "xenia/emulator.h"
#include "xenia/gpu/graphics_system.h"
#include "xenia/gpu/null/null_graphics_system.h"
#include "xenia/gpu/vulkan/vulkan_command_processor.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xam/achievement_manager.h"
#include "xenia/kernel/xam/profile_manager.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xconfig.h"
#include "xenia/libretro/audio.h"
#include "xenia/libretro/graphics_system.h"
#include "xenia/libretro/input.h"
#include "xenia/ui/imgui_crash_dialog.h"
#include "xenia/ui/vulkan/vulkan_presenter.h"
#include "xenia/ui/vulkan/vulkan_provider.h"
#include "xenia/vfs/devices/host_path_device.h"
#include "xenia/vfs/virtual_file_system.h"
#include "xenia/xbox.h"

DECLARE_int32(draw_resolution_scale_x);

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

// The console's language setting, as the system settings write it.
void SetLanguage(Emulator& emulator, uint32_t language) {
  if (language == 0 || language >= uint32_t(XLanguage::kMaxLanguages)) {
    return;
  }
  const xe::be<uint32_t> value = language;
  emulator.kernel_state()->xconfig()->WriteSetting(
      kernel::XCONFIG_USER_CATEGORY, kernel::XCONFIG_USER_LANGUAGE, &value);
}

bool SameGamertag(const std::string& a, const std::string& b) {
  return a.size() == b.size() &&
         std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
           return std::tolower(static_cast<unsigned char>(x)) ==
                  std::tolower(static_cast<unsigned char>(y));
         });
}

// Gives a profile a new gamertag, as Xenia's own profile editor does.
bool Rename(kernel::xam::ProfileManager& profiles, uint64_t xuid,
            const std::string& gamertag) {
  const kernel::xam::X_XAMACCOUNTINFO* original = profiles.GetAccount(xuid);
  if (!original) {
    return false;
  }
  kernel::xam::X_XAMACCOUNTINFO account = *original;
  std::ranges::fill(account.gamertag, u'\0');
  string_util::copy_and_swap_truncating(
      account.gamertag, xe::to_utf16(gamertag), std::size(account.gamertag));
  profiles.MountProfile(xuid);
  const bool renamed = profiles.UpdateAccount(xuid, &account);
  profiles.DismountProfile(xuid);
  return renamed;
}

// Player 1's profile, signed in before the game starts, as the standalone app
// does with a profile chosen to log in on boot. Games that need a signed-in
// player (most do for saves, some to leave their title screen) would
// otherwise ask Xenia's sign-in dialog, which has no window here. Profiles
// live in the content folder.
//   A name given: the profile with that gamertag; else a new one when there
//   is none; else player 1's profile (the lowest XUID) renamed, so its saves
//   follow the new name.
//   No name: the lowest-XUID profile, made as "Player" when there is none.
void SignInPlayerOne(Emulator& emulator, const std::string& name) {
  kernel::xam::ProfileManager* profiles =
      emulator.kernel_state()->xam_state()->profile_manager();
  const std::string gamertag = name.empty() ? kDefaultGamertag : name;
  const auto* accounts = profiles->GetAccounts();
  uint64_t xuid = 0;
  if (!name.empty()) {
    for (const auto& [id, account] : *accounts) {
      if (SameGamertag(account.GetGamertagString(), gamertag)) {
        xuid = id;
        break;
      }
    }
  }
  if (!xuid && accounts->empty()) {
    if (!profiles->CreateProfile(gamertag, false)) {
      XELOGE("Xenia for Emutastic: could not make the profile \"{}\"",
             gamertag);
      return;
    }
    XELOGI("Xenia for Emutastic: made the profile \"{}\"", gamertag);
  }
  if (!xuid && !accounts->empty()) {
    xuid = accounts->begin()->first;
  }
  if (!xuid) {
    return;
  }
  // Renamed also when only the capitals differ: games show it as written.
  const std::string old_name = profiles->GetAccount(xuid)->GetGamertagString();
  const bool rename = !name.empty() && old_name != gamertag;
  // Xenia signs in the last session's profile as it starts. A profile is
  // renamed signed out (renaming mounts and unmounts its package, as Xenia's
  // own editor does for profiles not signed in), then signed in again so the
  // game sees the new name.
  const kernel::xam::UserProfile* signed_in = profiles->GetProfile(uint8_t(0));
  if (signed_in && signed_in->xuid() == xuid) {
    if (!rename) {
      return;
    }
    profiles->Logout(0, false);
  }
  if (rename) {
    if (Rename(*profiles, xuid, gamertag)) {
      XELOGI("Xenia for Emutastic: renamed the profile \"{}\" to \"{}\"",
             old_name, gamertag);
    } else {
      XELOGE("Xenia for Emutastic: could not rename the profile \"{}\"",
             old_name);
    }
  }
  profiles->Login(xuid, 0);
  XELOGI("Xenia for Emutastic: signed in \"{}\" ({:016X}) as player 1",
         profiles->GetAccount(xuid)->GetGamertagString(), xuid);
}

}  // namespace

Session::~Session() {
  if (pause_watch_.joinable()) {
    {
      std::lock_guard<std::mutex> lock(pause_mutex_);
      stopping_ = true;
    }
    pause_wake_.notify_all();
    pause_watch_.join();
  }
  if (!emulator_) {
    return;
  }
  // The title is terminated running: a paused emulator's threads are
  // suspended and could not finish.
  if (emulator_->is_paused()) {
    emulator_->Resume();
  }
  if (emulator_->is_title_open()) {
    XELOGI("Xenia for Emutastic: terminating the title");
    emulator_->TerminateTitle();
  }
  XELOGI("Xenia for Emutastic: destroying the emulator");
  emulator_.reset();
  XELOGI("Xenia for Emutastic: emulator destroyed");
}

void Session::Ran() {
  std::lock_guard<std::mutex> lock(pause_mutex_);
  last_run_ = std::chrono::steady_clock::now();
  if (paused_) {
    emulator_->Resume();
    paused_ = false;
    XELOGI("Xenia for Emutastic: resumed (the frontend runs again)");
  }
}

bool Session::paused() const {
  std::lock_guard<std::mutex> lock(pause_mutex_);
  return paused_;
}

void Session::WatchForPause() {
  std::unique_lock<std::mutex> lock(pause_mutex_);
  while (!stopping_) {
    pause_wake_.wait_for(lock, kPauseAfter / 4);
    if (stopping_ || paused_ ||
        std::chrono::steady_clock::now() - last_run_ < kPauseAfter) {
      continue;
    }
    emulator_->Pause();
    paused_ = true;
    XELOGI("Xenia for Emutastic: paused (the frontend stopped running)");
  }
}

ui::vulkan::VulkanPresenter* Session::presenter() const {
  if (!emulator_ || !has_vulkan_ || !emulator_->graphics_system()) {
    return nullptr;
  }
  return static_cast<ui::vulkan::VulkanPresenter*>(
      emulator_->graphics_system()->presenter());
}

bool Session::BuildingShaders() const {
  if (loading_shader_storage_) {
    return true;
  }
  if (!emulator_ || !has_vulkan_ || !emulator_->graphics_system()) {
    return false;
  }
  auto* command_processor = static_cast<gpu::vulkan::VulkanCommandProcessor*>(
      emulator_->graphics_system()->command_processor());
  return command_processor && command_processor->IsCreatingPipelines();
}

std::vector<Notification> Session::TakeNotifications() {
  std::lock_guard<std::mutex> lock(notification_mutex_);
  return std::exchange(notifications_, {});
}

void Session::Notify(Notification notification) {
  std::lock_guard<std::mutex> lock(notification_mutex_);
  notifications_.push_back(std::move(notification));
}

std::string Session::fatal_reason() const {
  std::lock_guard<std::mutex> lock(notification_mutex_);
  return fatal_reason_;
}

// The report Xenia would show in its crash dialog goes to the log, with what a
// bug report needs that the report leaves out (the GPU and its driver, the
// internal resolution); the player gets a plain sentence.
void Session::OnCrashReport(const ui::CrashReport& report) {
  std::string text = ui::FormatCrashReport(report);
  if (has_vulkan_ && emulator_->graphics_system()) {
    auto* provider = static_cast<ui::vulkan::VulkanProvider*>(
        emulator_->graphics_system()->provider());
    if (provider && provider->vulkan_device()) {
      const auto& properties = provider->vulkan_device()->properties();
      const uint32_t v = properties.driverVersion;
      // NVIDIA packs its driver version as 10.8.8.6 bits; the others use the
      // Vulkan version layout.
      const std::string driver =
          properties.vendorID == 0x10DE
              ? fmt::format("{}.{}.{}", v >> 22, (v >> 14) & 0xFF,
                            (v >> 6) & 0xFF)
              : fmt::format("{}.{}.{}", VK_API_VERSION_MAJOR(v),
                            VK_API_VERSION_MINOR(v), VK_API_VERSION_PATCH(v));
      text += fmt::format(
          "GPU: {} (vendor {:04X}, device {:04X}), driver {}, Vulkan {}.{}\n",
          properties.deviceName, properties.vendorID, properties.deviceID,
          driver, VK_API_VERSION_MAJOR(properties.apiVersion),
          VK_API_VERSION_MINOR(properties.apiVersion));
    }
  }
  text +=
      fmt::format("Internal resolution: {}x\n", cvars::draw_resolution_scale_x);
  XELOGE("Xenia for Emutastic: crash report\n{}", text);
  xe::FlushLog();
  crash_reported_ = true;

  if (report.heading == "The graphics device was lost") {
    std::lock_guard<std::mutex> lock(notification_mutex_);
    fatal_reason_ =
        "the graphics driver stopped responding (the GPU hung or crashed); a "
        "lower Internal Resolution may help";
  } else {
    // A guest crash or a kernel bug check: Xenia stops the thread, and the
    // game may stop responding or go on without it.
    Notify(
        {"The game crashed in Xenia and may stop responding. The details "
         "are in the log.",
         20000, 3});
  }
}

void Session::EarnFirstLockedAchievement() {
  kernel::KernelState* kernel = emulator_ ? emulator_->kernel_state() : nullptr;
  if (!kernel || !emulator_->is_title_open()) {
    return;
  }
  const auto user = kernel->xam_state()->GetUserProfile(uint32_t(0));
  if (!user) {
    return;
  }
  auto* achievements = kernel->achievement_manager();
  for (const auto& achievement : achievements->GetTitleAchievements(
           user->xuid(), emulator_->title_id())) {
    if (!achievement.IsUnlocked()) {
      achievements->EarnAchievement(user->xuid(), emulator_->title_id(),
                                    achievement.achievement_id);
      return;
    }
  }
  XELOGW("Xenia for Emutastic: no locked achievement to unlock");
}

std::unique_ptr<Session> Session::Start(
    const SessionPaths& paths, const std::filesystem::path& game,
    const SessionSettings& settings,
    std::unique_ptr<ui::vulkan::VulkanProvider> provider, std::string& error) {
  std::unique_ptr<Session> session(new Session());
  session->emulator_ = std::make_unique<Emulator>(
      "", paths.storage_root, paths.content_root, paths.cache_root);
  Emulator& emulator = *session->emulator_;
  session->has_vulkan_ = provider != nullptr;
  // The factory runs once, inside Setup.
  auto* pending_provider = &provider;

  emulator.on_shader_storage_initialization.AddListener(
      [raw = session.get()](bool loading) {
        raw->loading_shader_storage_ = loading;
      });
  emulator.on_achievement_earned.AddListener(
      [raw = session.get()](const std::string_view text) {
        XELOGI("Xenia for Emutastic: {}", text);
        raw->Notify({std::string(text), 5000, 2});
      });
  emulator.set_host_crash_reporter(
      [raw = session.get()](const ui::CrashReport& report) {
        raw->OnCrashReport(report);
      });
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
  SetLanguage(emulator, settings.language);
  SignInPlayerOne(emulator, settings.profile_name);

  result = emulator.LaunchPath(game);
  if (XFAILED(result)) {
    error = fmt::format("the game failed to launch ({:08X})", result);
    // Logged before the teardown, so the reason survives whatever happens
    // in it.
    XELOGE("Xenia for Emutastic: {}", error);
    xe::FlushLog();
    return nullptr;
  }
  session->last_run_ = std::chrono::steady_clock::now();
  session->pause_watch_ =
      std::thread([raw = session.get()] { raw->WatchForPause(); });
  return session;
}

}  // namespace libretro
}  // namespace xe
