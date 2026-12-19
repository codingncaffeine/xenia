/**
 ******************************************************************************
 * Xenia for Emutastic : Xbox 360 libretro core built on Xenia Canary         *
 ******************************************************************************
 * Copyright 2026 The Xenia for Emutastic authors. All rights reserved.       *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_LIBRETRO_AUDIO_H_
#define XENIA_LIBRETRO_AUDIO_H_

#include <cstddef>
#include <cstdint>
#include <memory>

#include "libretro/libretro.h"
#include "xenia/apu/audio_system.h"

namespace xe {
namespace libretro {
namespace audio {

// The rate the core hands sound to the frontend at.
constexpr uint32_t kSampleRate = 48000;

// Xenia's audio system for the core: every driver it makes writes into the
// core's mixer instead of a sound device.
std::unique_ptr<apu::AudioSystem> CreateSystem(cpu::Processor* processor);

// Gives the frontend this run's sound, mixed to 16-bit stereo: `frames`
// frames, more when the guest has run ahead of the cushion the mixer keeps.
// Silence fills in before the game's first sound and while it stalls.
void Drain(retro_audio_sample_batch_t batch, size_t frames);

struct Stats {
  // Frames the game's own audio clients submitted (256 samples each).
  uint64_t guest_frames = 0;
  // Milliseconds from the first submitted frame to the last.
  double guest_span_ms = 0.0;
  // Stereo frames handed to the frontend: game sound and silence.
  uint64_t drained_frames = 0;
  uint64_t silent_frames = 0;
  // Runs that had to pad game sound with silence after it started.
  uint64_t underruns = 0;
  // Runs longer or shorter than a frame's worth (catching up after a late
  // run, or rebuilding the cushion after a stall).
  uint64_t resized_runs = 0;
  // Game sound dropped as a backlog after a long hitch of the frontend.
  uint64_t dropped_frames = 0;
};

// The counts since the last Reset.
Stats GetStats();
// Forgets the last game's counts and waits for the next game's first sound.
void Reset();

}  // namespace audio
}  // namespace libretro
}  // namespace xe

#endif  // XENIA_LIBRETRO_AUDIO_H_
