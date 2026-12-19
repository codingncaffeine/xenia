/**
 ******************************************************************************
 * Xenia for Emutastic : Xbox 360 libretro core built on Xenia Canary         *
 ******************************************************************************
 * Copyright 2026 The Xenia for Emutastic authors. All rights reserved.       *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_LIBRETRO_SESSION_H_
#define XENIA_LIBRETRO_SESSION_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace xe {
class Emulator;
namespace ui {
struct CrashReport;
namespace vulkan {
class VulkanPresenter;
class VulkanProvider;
}  // namespace vulkan
}  // namespace ui
}  // namespace xe

namespace xe {
namespace libretro {

// The folders a session keeps its data in (PLAN D10).
struct SessionPaths {
  std::filesystem::path storage_root;
  std::filesystem::path content_root;
  std::filesystem::path cache_root;
};

// What the frontend chose for the console, applied before the game starts.
struct SessionSettings {
  // Player 1's profile (gamertag): signed in, made or the player 1 profile
  // renamed to it. Empty: the first profile, made as "Player" when there is
  // none.
  std::string profile_name;
  // The console's language (Xenia's XLanguage: 1 English ... 17 Simplified
  // Chinese), which games show their text in.
  uint32_t language = 1;
};

// A message for the player, for the frontend's message area.
struct Notification {
  std::string text;
  unsigned duration_ms = 5000;
  unsigned priority = 2;
};

// One game's run: a whole Emulator, built for the game and destroyed with it.
// Nothing of one session is reused by the next (PLAN phase 1).
class Session {
 public:
  ~Session();

  // Builds the emulator (no window) and launches the game. With a provider
  // (the frontend's Vulkan device) Xenia's Vulkan GPU draws the picture;
  // without one the null GPU runs the game with no picture. Returns null,
  // with the reason in `error`, if either fails.
  static std::unique_ptr<Session> Start(
      const SessionPaths& paths, const std::filesystem::path& game,
      const SessionSettings& settings,
      std::unique_ptr<ui::vulkan::VulkanProvider> provider, std::string& error);

  Emulator* emulator() const { return emulator_.get(); }

  // The presenter that keeps the guest output; null with the null GPU.
  ui::vulkan::VulkanPresenter* presenter() const;

  // Called at the start of every retro_run. When the frontend stops calling
  // it (its menu is open, it is paused) the emulator is paused after
  // kPauseAfter, so the game's clock and sound stop with it (PLAN D6); the
  // next call resumes it.
  void Ran();
  static constexpr std::chrono::milliseconds kPauseAfter{100};
  bool paused() const;

  // Whether Xenia is building shaders: loading the stored ones as the game
  // starts, or creating new ones in the background.
  bool BuildingShaders() const;

  // Notifications for the player (achievement unlocks, a guest crash) since
  // the last call, oldest first.
  std::vector<Notification> TakeNotifications();

  // Whether a crash report went to the log already, and for a lost graphics
  // device the reason to give the player instead of Xenia's message. Read by
  // the fatal error handler.
  bool crash_reported() const { return crash_reported_; }
  std::string fatal_reason() const;

  // Test switch: unlocks the running title's first locked achievement for
  // player 1, as the game would.
  void EarnFirstLockedAchievement();

 private:
  Session() = default;
  void WatchForPause();
  void OnCrashReport(const ui::CrashReport& report);
  void Notify(Notification notification);

  std::unique_ptr<Emulator> emulator_;
  bool has_vulkan_ = false;
  std::atomic<bool> loading_shader_storage_{false};

  mutable std::mutex notification_mutex_;
  std::vector<Notification> notifications_;
  std::atomic<bool> crash_reported_{false};
  std::string fatal_reason_;

  mutable std::mutex pause_mutex_;
  std::condition_variable pause_wake_;
  std::chrono::steady_clock::time_point last_run_ =
      std::chrono::steady_clock::now();
  bool paused_ = false;
  bool stopping_ = false;
  std::thread pause_watch_;
};

}  // namespace libretro
}  // namespace xe

#endif  // XENIA_LIBRETRO_SESSION_H_
