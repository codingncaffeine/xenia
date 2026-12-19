/**
 ******************************************************************************
 * Xenia for Emutastic : Xbox 360 libretro core built on Xenia Canary         *
 ******************************************************************************
 * Copyright 2026 The Xenia for Emutastic authors. All rights reserved.       *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_LIBRETRO_CONTENT_H_
#define XENIA_LIBRETRO_CONTENT_H_

#include <filesystem>
#include <mutex>

namespace xe {
class Emulator;
namespace libretro {
namespace content {

// The add-on installer (PLAN D11). Content goes in through Xenia's own
// installer: into the running game's emulator when a game runs (the game is
// told new content arrived), else into an emulator made just for installing
// (no picture, no sound), kept until xfe_content_close or the next game.
//
// The core holds this lock while a game's emulator starts or ends, and the
// installer while it installs, so neither sees the other half done.
std::mutex& Lock();

// The running game's emulator and its storage folder, or null when none runs.
// Called under Lock().
void SetRunning(Emulator* emulator, const std::filesystem::path& storage_root);

// Destroys the installing emulator, if there is one. Called under Lock()
// before a game's emulator is made: only one emulator exists at a time.
void CloseIdle();

}  // namespace content
}  // namespace libretro
}  // namespace xe

#endif  // XENIA_LIBRETRO_CONTENT_H_
