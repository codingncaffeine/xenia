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

#include <filesystem>
#include <memory>
#include <string>

namespace xe {
class Emulator;
}  // namespace xe

namespace xe {
namespace libretro {

// The folders a session keeps its data in (PLAN D10).
struct SessionPaths {
  std::filesystem::path storage_root;
  std::filesystem::path content_root;
  std::filesystem::path cache_root;
};

// One game's run: a whole Emulator, built for the game and destroyed with it.
// Nothing of one session is reused by the next (PLAN phase 1).
class Session {
 public:
  ~Session();

  // Builds the emulator (no window, no presentation) and launches the game.
  // Returns null, with the reason in `error`, if either fails.
  static std::unique_ptr<Session> Start(const SessionPaths& paths,
                                        const std::filesystem::path& game,
                                        std::string& error);

  Emulator* emulator() const { return emulator_.get(); }

 private:
  Session() = default;

  std::unique_ptr<Emulator> emulator_;
};

}  // namespace libretro
}  // namespace xe

#endif  // XENIA_LIBRETRO_SESSION_H_
