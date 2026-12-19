/**
 ******************************************************************************
 * Xenia for Emutastic : Xbox 360 libretro core built on Xenia Canary         *
 ******************************************************************************
 * Copyright 2026 The Xenia for Emutastic authors. All rights reserved.       *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_LIBRETRO_INPUT_H_
#define XENIA_LIBRETRO_INPUT_H_

#include <cstddef>
#include <cstdint>
#include <memory>

#include "libretro/libretro.h"
#include "xenia/hid/input_driver.h"

namespace xe {
namespace libretro {
namespace input {

constexpr unsigned kPorts = 4;

// Xenia's input driver for the core: the guest reads the pads the last run
// saw, and its rumble goes back to the frontend on the next run.
std::unique_ptr<hid::InputDriver> CreateDriver(ui::Window* window,
                                               size_t window_z_order);

struct PollOptions {
  // Pads 1 to `connected` are plugged in; the guest sees the others empty.
  unsigned connected = 1;
  // Holding Back (the RetroPad's Select) + Start for a second presses Guide.
  bool guide_chord = true;
};

// Reads the frontend's pads (on the frontend's thread, in retro_run, after
// input_poll) and sends the guest's latest rumble to it.
void Poll(retro_input_state_t state, retro_set_rumble_state_t rumble,
          const PollOptions& options);

// Forgets the last game's pads and rumble (stopping any rumble left on).
void Reset(retro_set_rumble_state_t rumble);

}  // namespace input
}  // namespace libretro
}  // namespace xe

#endif  // XENIA_LIBRETRO_INPUT_H_
