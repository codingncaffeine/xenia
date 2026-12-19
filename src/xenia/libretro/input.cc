/**
 ******************************************************************************
 * Xenia for Emutastic : Xbox 360 libretro core built on Xenia Canary         *
 ******************************************************************************
 * Copyright 2026 The Xenia for Emutastic authors. All rights reserved.       *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/libretro/input.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <mutex>

#include "xenia/base/clock.h"
#include "xenia/hid/hid_flags.h"
#include "xenia/hid/input.h"
#include "xenia/ui/virtual_key.h"

namespace xe {
namespace libretro {
namespace input {

namespace {

// Keystroke repeat, as Xenia's SDL driver (and XInput) does it.
constexpr uint32_t kRepeatDelayMs = 400;
constexpr uint32_t kRepeatRateMs = 100;
// Where an analog input becomes a keystroke (the SDL driver's thresholds).
constexpr int16_t kThumbThreshold = 0x4E00;
constexpr uint8_t kTriggerThreshold = 0x1F;
// Frames Select + Start are held before Guide is pressed (one second).
constexpr unsigned kGuideChordFrames = 60;
// A steady rumble is sent again this often (frames): frontends may run a
// motor for a few seconds per call (Emutastic: five).
constexpr unsigned kRumbleRefreshFrames = 60;

constexpr uint16_t kAllButtons = 0xF3FF;

struct Pad {
  uint16_t buttons = 0;
  uint8_t left_trigger = 0;
  uint8_t right_trigger = 0;
  int16_t thumb_lx = 0;
  int16_t thumb_ly = 0;
  int16_t thumb_rx = 0;
  int16_t thumb_ry = 0;

  bool operator==(const Pad&) const = default;
};

enum class RepeatState { kIdle, kWaiting, kRepeating };

struct Keystrokes {
  uint64_t buttons = 0;
  RepeatState repeat_state = RepeatState::kIdle;
  uint8_t repeat_index = 0;
  uint32_t repeat_time = 0;
};

// What the guest's threads and the frontend's thread share.
struct Shared {
  std::mutex mutex;
  unsigned connected = 1;
  std::array<Pad, kPorts> pads{};
  std::array<uint32_t, kPorts> packets{};
  std::array<uint16_t, kPorts> rumble_left{};
  std::array<uint16_t, kPorts> rumble_right{};
  std::array<Keystrokes, kPorts> keystrokes{};
};
Shared shared;

// The frontend thread's own state.
std::array<unsigned, kPorts> chord_frames{};
// After Guide, Back and Start stay hidden until both are let go, so the game
// does not see a stray press of either.
std::array<bool, kPorts> chord_hold{};
std::array<uint16_t, kPorts> sent_left{};
std::array<uint16_t, kPorts> sent_right{};
std::array<unsigned, kPorts> rumble_age{};

// Keystroke order (also the order of events when several change at once),
// as in Xenia's SDL driver: bits 0-15 are the button field, 16-17 the
// triggers, 18-25 the left stick's directions, 26-33 the right stick's.
constexpr std::array<ui::VirtualKey, 34> kVirtualKeys = {
    ui::VirtualKey::kXInputPadDpadUp,
    ui::VirtualKey::kXInputPadDpadDown,
    ui::VirtualKey::kXInputPadDpadLeft,
    ui::VirtualKey::kXInputPadDpadRight,
    ui::VirtualKey::kXInputPadStart,
    ui::VirtualKey::kXInputPadBack,
    ui::VirtualKey::kXInputPadLThumbPress,
    ui::VirtualKey::kXInputPadRThumbPress,
    ui::VirtualKey::kXInputPadLShoulder,
    ui::VirtualKey::kXInputPadRShoulder,
    ui::VirtualKey::kXInputPadGuide,
    ui::VirtualKey::kNone,
    ui::VirtualKey::kXInputPadA,
    ui::VirtualKey::kXInputPadB,
    ui::VirtualKey::kXInputPadX,
    ui::VirtualKey::kXInputPadY,
    ui::VirtualKey::kXInputPadLTrigger,
    ui::VirtualKey::kXInputPadRTrigger,
    ui::VirtualKey::kXInputPadLThumbUp,
    ui::VirtualKey::kXInputPadLThumbDown,
    ui::VirtualKey::kXInputPadLThumbRight,
    ui::VirtualKey::kXInputPadLThumbLeft,
    ui::VirtualKey::kXInputPadLThumbUpLeft,
    ui::VirtualKey::kXInputPadLThumbUpRight,
    ui::VirtualKey::kXInputPadLThumbDownRight,
    ui::VirtualKey::kXInputPadLThumbDownLeft,
    ui::VirtualKey::kXInputPadRThumbUp,
    ui::VirtualKey::kXInputPadRThumbDown,
    ui::VirtualKey::kXInputPadRThumbRight,
    ui::VirtualKey::kXInputPadRThumbLeft,
    ui::VirtualKey::kXInputPadRThumbUpLeft,
    ui::VirtualKey::kXInputPadRThumbUpRight,
    ui::VirtualKey::kXInputPadRThumbDownRight,
    ui::VirtualKey::kXInputPadRThumbDownLeft,
};

// The pad's buttons plus its analog inputs past their thresholds, as one bit
// field in kVirtualKeys order.
uint64_t KeyField(const Pad& pad) {
  uint64_t f = pad.buttons;
  f |= uint64_t(pad.left_trigger > kTriggerThreshold) << 16;
  f |= uint64_t(pad.right_trigger > kTriggerThreshold) << 17;
  const int16_t sticks[2][2] = {{pad.thumb_lx, pad.thumb_ly},
                                {pad.thumb_rx, pad.thumb_ry}};
  for (unsigned s = 0; s < 2; ++s) {
    const unsigned base = 18 + s * 8;
    const int16_t x = sticks[s][0], y = sticks[s][1];
    bool up = y > kThumbThreshold, down = y < -kThumbThreshold;
    bool right = x > kThumbThreshold, left = x < -kThumbThreshold;
    // A diagonal is its own key, not its two directions.
    if (up && left) {
      f |= uint64_t(1) << (base + 4);
      up = left = false;
    }
    if (up && right) {
      f |= uint64_t(1) << (base + 5);
      up = right = false;
    }
    if (down && right) {
      f |= uint64_t(1) << (base + 6);
      down = right = false;
    }
    if (down && left) {
      f |= uint64_t(1) << (base + 7);
      down = left = false;
    }
    f |= uint64_t(up) << base;
    f |= uint64_t(down) << (base + 1);
    f |= uint64_t(right) << (base + 2);
    f |= uint64_t(left) << (base + 3);
  }
  return f;
}

void FillKeystroke(hid::X_INPUT_KEYSTROKE* out, ui::VirtualKey key,
                   uint32_t user, uint16_t flags) {
  out->virtual_key = uint16_t(key);
  out->unicode = 0;
  out->flags = flags;
  out->user_index = uint8_t(user);
  out->hid_code = 0;
}

class LibretroInputDriver final : public hid::InputDriver {
 public:
  LibretroInputDriver(ui::Window* window, size_t window_z_order)
      : InputDriver(window, window_z_order) {}

  X_STATUS Setup() override { return X_STATUS_SUCCESS; }

  X_RESULT GetCapabilities(uint32_t user_index, uint32_t flags,
                           hid::X_INPUT_CAPABILITIES* out_caps) override {
    if (user_index >= kPorts || !out_caps) {
      return X_ERROR_BAD_ARGUMENTS;
    }
    {
      std::lock_guard<std::mutex> lock(shared.mutex);
      if (user_index >= shared.connected) {
        return X_ERROR_DEVICE_NOT_CONNECTED;
      }
    }
    std::memset(out_caps, 0, sizeof(*out_caps));
    out_caps->type = hid::XINPUT_DEVTYPE_GAMEPAD;
    out_caps->sub_type = hid::XINPUT_DEVSUBTYPE_GAMEPAD;
    out_caps->flags = 0;
    out_caps->gamepad.buttons =
        kAllButtons | (cvars::guide_button ? hid::X_INPUT_GAMEPAD_GUIDE : 0);
    out_caps->gamepad.left_trigger = 0xFF;
    out_caps->gamepad.right_trigger = 0xFF;
    out_caps->gamepad.thumb_lx = int16_t(-1);
    out_caps->gamepad.thumb_ly = int16_t(-1);
    out_caps->gamepad.thumb_rx = int16_t(-1);
    out_caps->gamepad.thumb_ry = int16_t(-1);
    out_caps->vibration.left_motor_speed = 0xFFFF;
    out_caps->vibration.right_motor_speed = 0xFFFF;
    return X_ERROR_SUCCESS;
  }

  X_RESULT GetState(uint32_t user_index,
                    hid::X_INPUT_STATE* out_state) override {
    if (user_index >= kPorts || !out_state) {
      return X_ERROR_BAD_ARGUMENTS;
    }
    std::lock_guard<std::mutex> lock(shared.mutex);
    if (user_index >= shared.connected) {
      return X_ERROR_DEVICE_NOT_CONNECTED;
    }
    const Pad& pad = shared.pads[user_index];
    out_state->packet_number = shared.packets[user_index];
    out_state->gamepad.buttons = pad.buttons;
    out_state->gamepad.left_trigger = pad.left_trigger;
    out_state->gamepad.right_trigger = pad.right_trigger;
    out_state->gamepad.thumb_lx = pad.thumb_lx;
    out_state->gamepad.thumb_ly = pad.thumb_ly;
    out_state->gamepad.thumb_rx = pad.thumb_rx;
    out_state->gamepad.thumb_ry = pad.thumb_ry;
    return X_ERROR_SUCCESS;
  }

  X_RESULT SetState(uint32_t user_index,
                    hid::X_INPUT_VIBRATION* vibration) override {
    if (user_index >= kPorts || !vibration) {
      return X_ERROR_BAD_ARGUMENTS;
    }
    std::lock_guard<std::mutex> lock(shared.mutex);
    if (user_index >= shared.connected) {
      return X_ERROR_DEVICE_NOT_CONNECTED;
    }
    // Sent to the frontend on the next run (only its thread may call it).
    shared.rumble_left[user_index] = vibration->left_motor_speed;
    shared.rumble_right[user_index] = vibration->right_motor_speed;
    return X_ERROR_SUCCESS;
  }

  // XInputGetKeystroke: one key event per call, ups before downs, with the
  // held key repeating.
  X_RESULT GetKeystroke(uint32_t users, uint32_t flags,
                        hid::X_INPUT_KEYSTROKE* out_keystroke) override {
    const bool any_user = users == XUserIndexAny;
    if ((users >= kPorts && !any_user) || !out_keystroke) {
      return X_ERROR_BAD_ARGUMENTS;
    }
    std::lock_guard<std::mutex> lock(shared.mutex);
    const uint32_t first = any_user ? 0 : users;
    const uint32_t end = any_user ? kPorts : users + 1;
    const uint32_t now = uint32_t(Clock::QueryGuestUptimeMillis());
    for (uint32_t user = first; user < end; ++user) {
      if (user >= shared.connected) {
        if (any_user) {
          continue;
        }
        return X_ERROR_DEVICE_NOT_CONNECTED;
      }
      Keystrokes& last = shared.keystrokes[user];
      const uint64_t current = KeyField(shared.pads[user]);

      if (last.repeat_state == RepeatState::kWaiting &&
          now - last.repeat_time > kRepeatDelayMs) {
        last.repeat_state = RepeatState::kRepeating;
      }
      if (last.repeat_state == RepeatState::kRepeating &&
          now - last.repeat_time > kRepeatRateMs) {
        last.repeat_time = now;
        FillKeystroke(
            out_keystroke, kVirtualKeys[last.repeat_index], user,
            hid::X_INPUT_KEYSTROKE_KEYDOWN | hid::X_INPUT_KEYSTROKE_REPEAT);
        return X_ERROR_SUCCESS;
      }

      const uint64_t changed = current ^ last.buttons;
      if (!changed) {
        continue;
      }
      // Ups first, so a stick moving from up-left to left lets up-left go
      // before left goes down (XInput's order).
      for (int pass = 0; pass < 2; ++pass) {
        const bool up_pass = pass == 0;
        for (uint8_t i = 0; i < uint8_t(kVirtualKeys.size()); ++i) {
          const uint64_t bit = uint64_t(1) << i;
          if (!(changed & bit) || kVirtualKeys[i] == ui::VirtualKey::kNone) {
            continue;
          }
          const bool pressed = (current & bit) != 0;
          if (up_pass && !pressed) {
            FillKeystroke(out_keystroke, kVirtualKeys[i], user,
                          hid::X_INPUT_KEYSTROKE_KEYUP);
            last.buttons &= ~bit;
            last.repeat_state = RepeatState::kIdle;
            return X_ERROR_SUCCESS;
          }
          if (!up_pass && pressed) {
            FillKeystroke(out_keystroke, kVirtualKeys[i], user,
                          hid::X_INPUT_KEYSTROKE_KEYDOWN);
            last.buttons |= bit;
            last.repeat_state = RepeatState::kWaiting;
            last.repeat_index = i;
            last.repeat_time = now;
            return X_ERROR_SUCCESS;
          }
        }
      }
    }
    return X_ERROR_EMPTY;
  }

  hid::InputType GetInputType() const override {
    return hid::InputType::Controller;
  }
};

uint8_t AnalogButton(retro_input_state_t state, unsigned port, unsigned id) {
  const int value =
      state(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_BUTTON, id);
  if (value > 0) {
    return uint8_t(std::min(255, value / 128));
  }
  return state(port, RETRO_DEVICE_JOYPAD, 0, id) ? 0xFF : 0x00;
}

int16_t Axis(retro_input_state_t state, unsigned port, unsigned index,
             unsigned id, bool invert) {
  const int value = state(port, RETRO_DEVICE_ANALOG, index, id);
  return int16_t(std::clamp(invert ? -value : value, -32768, 32767));
}

// One RetroPad as a 360 pad. The RetroPad's face buttons are named by
// position as on a SNES pad, so the bottom one (B) is the 360's A.
Pad ReadPad(retro_input_state_t state, unsigned port, bool guide_chord) {
  static constexpr std::pair<unsigned, uint16_t> kButtons[] = {
      {RETRO_DEVICE_ID_JOYPAD_UP, hid::X_INPUT_GAMEPAD_DPAD_UP},
      {RETRO_DEVICE_ID_JOYPAD_DOWN, hid::X_INPUT_GAMEPAD_DPAD_DOWN},
      {RETRO_DEVICE_ID_JOYPAD_LEFT, hid::X_INPUT_GAMEPAD_DPAD_LEFT},
      {RETRO_DEVICE_ID_JOYPAD_RIGHT, hid::X_INPUT_GAMEPAD_DPAD_RIGHT},
      {RETRO_DEVICE_ID_JOYPAD_START, hid::X_INPUT_GAMEPAD_START},
      {RETRO_DEVICE_ID_JOYPAD_SELECT, hid::X_INPUT_GAMEPAD_BACK},
      {RETRO_DEVICE_ID_JOYPAD_L3, hid::X_INPUT_GAMEPAD_LEFT_THUMB},
      {RETRO_DEVICE_ID_JOYPAD_R3, hid::X_INPUT_GAMEPAD_RIGHT_THUMB},
      {RETRO_DEVICE_ID_JOYPAD_L, hid::X_INPUT_GAMEPAD_LEFT_SHOULDER},
      {RETRO_DEVICE_ID_JOYPAD_R, hid::X_INPUT_GAMEPAD_RIGHT_SHOULDER},
      {RETRO_DEVICE_ID_JOYPAD_B, hid::X_INPUT_GAMEPAD_A},
      {RETRO_DEVICE_ID_JOYPAD_A, hid::X_INPUT_GAMEPAD_B},
      {RETRO_DEVICE_ID_JOYPAD_Y, hid::X_INPUT_GAMEPAD_X},
      {RETRO_DEVICE_ID_JOYPAD_X, hid::X_INPUT_GAMEPAD_Y},
  };
  Pad pad;
  for (const auto& [id, bit] : kButtons) {
    if (state(port, RETRO_DEVICE_JOYPAD, 0, id)) {
      pad.buttons |= bit;
    }
  }
  pad.left_trigger = AnalogButton(state, port, RETRO_DEVICE_ID_JOYPAD_L2);
  pad.right_trigger = AnalogButton(state, port, RETRO_DEVICE_ID_JOYPAD_R2);
  // The RetroPad's Y axis points down, the 360's up.
  pad.thumb_lx = Axis(state, port, RETRO_DEVICE_INDEX_ANALOG_LEFT,
                      RETRO_DEVICE_ID_ANALOG_X, false);
  pad.thumb_ly = Axis(state, port, RETRO_DEVICE_INDEX_ANALOG_LEFT,
                      RETRO_DEVICE_ID_ANALOG_Y, true);
  pad.thumb_rx = Axis(state, port, RETRO_DEVICE_INDEX_ANALOG_RIGHT,
                      RETRO_DEVICE_ID_ANALOG_X, false);
  pad.thumb_ry = Axis(state, port, RETRO_DEVICE_INDEX_ANALOG_RIGHT,
                      RETRO_DEVICE_ID_ANALOG_Y, true);

  // Guide: Back + Start held for a second.
  constexpr uint16_t kChord =
      hid::X_INPUT_GAMEPAD_BACK | hid::X_INPUT_GAMEPAD_START;
  const bool both = (pad.buttons & kChord) == kChord;
  const bool either = (pad.buttons & kChord) != 0;
  if (!guide_chord) {
    chord_frames[port] = 0;
    chord_hold[port] = false;
    return pad;
  }
  if (both && !chord_hold[port]) {
    if (++chord_frames[port] >= kGuideChordFrames) {
      chord_hold[port] = true;
    }
  } else if (!both) {
    chord_frames[port] = 0;
  }
  if (chord_hold[port]) {
    if (!either) {
      chord_hold[port] = false;
    } else {
      pad.buttons &= uint16_t(~kChord);
      if (both) {
        pad.buttons |= hid::X_INPUT_GAMEPAD_GUIDE;
      }
    }
  }
  return pad;
}

void SendRumble(retro_set_rumble_state_t rumble, unsigned port, uint16_t left,
                uint16_t right) {
  const bool refresh =
      (left || right) && ++rumble_age[port] >= kRumbleRefreshFrames;
  if (left != sent_left[port] || refresh) {
    rumble(port, RETRO_RUMBLE_STRONG, left);
    sent_left[port] = left;
    rumble_age[port] = 0;
  }
  if (right != sent_right[port] || refresh) {
    rumble(port, RETRO_RUMBLE_WEAK, right);
    sent_right[port] = right;
    rumble_age[port] = 0;
  }
}

}  // namespace

std::unique_ptr<hid::InputDriver> CreateDriver(ui::Window* window,
                                               size_t window_z_order) {
  return std::make_unique<LibretroInputDriver>(window, window_z_order);
}

void Poll(retro_input_state_t state, retro_set_rumble_state_t rumble,
          const PollOptions& options) {
  const unsigned connected = std::clamp(options.connected, 1u, kPorts);
  std::array<Pad, kPorts> pads{};
  if (state) {
    for (unsigned port = 0; port < connected; ++port) {
      pads[port] = ReadPad(state, port, options.guide_chord);
    }
  }
  std::array<uint16_t, kPorts> left{}, right{};
  {
    std::lock_guard<std::mutex> lock(shared.mutex);
    shared.connected = connected;
    for (unsigned port = 0; port < kPorts; ++port) {
      if (!(pads[port] == shared.pads[port])) {
        shared.pads[port] = pads[port];
        ++shared.packets[port];
      }
      if (port >= connected) {
        // An unplugged pad's motors stop.
        shared.rumble_left[port] = 0;
        shared.rumble_right[port] = 0;
      }
      left[port] = shared.rumble_left[port];
      right[port] = shared.rumble_right[port];
    }
  }
  if (rumble) {
    for (unsigned port = 0; port < kPorts; ++port) {
      SendRumble(rumble, port, left[port], right[port]);
    }
  }
}

void Reset(retro_set_rumble_state_t rumble) {
  {
    std::lock_guard<std::mutex> lock(shared.mutex);
    shared.pads = {};
    shared.packets = {};
    shared.rumble_left = {};
    shared.rumble_right = {};
    shared.keystrokes = {};
  }
  for (unsigned port = 0; port < kPorts; ++port) {
    if (rumble) {
      SendRumble(rumble, port, 0, 0);
    }
    sent_left[port] = 0;
    sent_right[port] = 0;
    rumble_age[port] = 0;
    chord_frames[port] = 0;
    chord_hold[port] = false;
  }
}

}  // namespace input
}  // namespace libretro
}  // namespace xe
