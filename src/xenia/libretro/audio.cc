/**
 ******************************************************************************
 * Xenia for Emutastic : Xbox 360 libretro core built on Xenia Canary         *
 ******************************************************************************
 * Copyright 2026 The Xenia for Emutastic authors. All rights reserved.       *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/libretro/audio.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <deque>
#include <mutex>
#include <vector>

#include "xenia/apu/apu_flags.h"
#include "xenia/apu/audio_driver.h"
#include "xenia/apu/conversion.h"
#include "xenia/base/assert.h"
#include "xenia/base/logging.h"
#include "xenia/base/threading.h"

namespace xe {
namespace libretro {
namespace audio {

namespace {

using Clock = std::chrono::steady_clock;

// A game's audio client hands over 256 samples of 5.1 per frame.
constexpr uint32_t kClientFrameSamples =
    apu::AudioDriver::kChannelSamplesDefault;
// The sound kept back between runs (32 ms), so that the guest's frames
// (every 5.3 ms), the frontend's runs (every 16.7 ms) and the guest's short
// stalls never meet an empty ring.
constexpr size_t kCushionFrames = 6 * kClientFrameSamples;
// Past the cushion by this much (100 ms, after a long hitch of the frontend),
// the backlog is dropped rather than played late.
constexpr size_t kBacklogFrames = kSampleRate / 10;
// The level the ring is held at on average (53 ms). Games hand their sound
// over in blocks of up to 2048 samples, so the level swings by that much;
// held here, it stays above the cushion through a whole block.
constexpr size_t kTargetFrames = kCushionFrames + 4 * kClientFrameSamples;
// How much faster or slower than real time the ring may be played (0.5%, a
// pitch change no one hears): the guest's and the frontend's clocks drift by
// far less.
constexpr double kMaxRateCorrection = 0.005;
// How quickly the averaged level follows the ring (about half a second of
// runs), so a block's arrival is not mistaken for a trend.
constexpr double kLevelSmoothing = 1.0 / 32.0;

class Driver;

// Everything here is guarded by `mutex`: drivers submit on Xenia's audio
// threads, and the frontend drains on its own.
struct Mixer {
  std::mutex mutex;
  std::vector<Driver*> drivers;
  // Game sound has reached the cushion once since the last Reset.
  bool started = false;
  // The ring's level, averaged (kLevelSmoothing).
  double level = 0.0;
  Stats stats;
  Clock::time_point first_submit;
  std::vector<float> mix;
  std::vector<float> resampled;
  std::vector<int16_t> out;
};

Mixer& GetMixer() {
  static Mixer mixer;
  return mixer;
}

// One of Xenia's sound outputs: a game's audio client (paced by Xenia's audio
// worker in real time), or the media player (which decodes as fast as frame
// slots come back, so it never sets the pace). The ring holds stereo frames
// at kSampleRate; each submitted frame's slot goes back to Xenia once all the
// sound it became has been drained.
class Driver final : public apu::AudioDriver {
 public:
  Driver(xe::threading::Semaphore* semaphore, bool paced, uint32_t frequency,
         uint32_t channels, bool guest_format)
      : semaphore_(semaphore),
        paced_(paced),
        guest_format_(guest_format),
        channels_(channels),
        channel_samples_(guest_format ? kClientFrameSamples
                                      : kFrameSamplesMax / channels),
        step_(double(frequency) / double(kSampleRate)) {
    assert_not_null(semaphore_);
    stereo_.resize(size_t(channel_samples_) * 2);
  }
  ~Driver() override { Shutdown(); }

  bool Initialize() override {
    Mixer& mixer = GetMixer();
    std::lock_guard<std::mutex> lock(mixer.mutex);
    if (!registered_) {
      mixer.drivers.push_back(this);
      registered_ = true;
    }
    return true;
  }

  void Shutdown() override {
    Mixer& mixer = GetMixer();
    std::lock_guard<std::mutex> lock(mixer.mutex);
    if (!registered_) {
      return;
    }
    std::erase(mixer.drivers, this);
    registered_ = false;
    ring_.clear();
    frame_ends_.clear();
  }

  void SubmitFrame(float* samples) override {
    // The conversion runs outside the lock: only this thread touches stereo_.
    if (guest_format_) {
      apu::conversion::sequential_6_BE_to_interleaved_2_LE(
          stereo_.data(), samples, channel_samples_);
    } else if (channels_ == 1) {
      for (uint32_t i = 0; i < channel_samples_; ++i) {
        stereo_[i * 2] = stereo_[i * 2 + 1] = samples[i];
      }
    } else {
      std::copy_n(samples, size_t(channel_samples_) * 2, stereo_.data());
    }
    Mixer& mixer = GetMixer();
    std::lock_guard<std::mutex> lock(mixer.mutex);
    if (!registered_) {
      semaphore_->Release(1, nullptr);
      return;
    }
    const size_t before = ring_.size();
    Resample();
    const size_t added = (ring_.size() - before) / 2;
    if (!added) {
      // Nothing to wait for: the slot comes straight back.
      semaphore_->Release(1, nullptr);
    } else {
      frame_ends_.push_back(queued_ + added);
      queued_ += added;
    }
    if (paced_) {
      const Clock::time_point now = Clock::now();
      if (!mixer.stats.guest_frames) {
        mixer.first_submit = now;
      }
      ++mixer.stats.guest_frames;
      mixer.stats.guest_span_ms =
          std::chrono::duration<double, std::milli>(now - mixer.first_submit)
              .count();
    }
  }

  void Pause() override {
    std::lock_guard<std::mutex> lock(GetMixer().mutex);
    paused_ = true;
  }
  void Resume() override {
    std::lock_guard<std::mutex> lock(GetMixer().mutex);
    paused_ = false;
  }
  void SetVolume(float volume) override {
    std::lock_guard<std::mutex> lock(GetMixer().mutex);
    volume_ = volume;
  }

  // The rest is called with the mixer's lock held.
  bool paced() const { return paced_; }
  bool active() const { return !paused_; }
  size_t queued_frames() const { return ring_.size() / 2; }

  // Adds up to `frames` frames of this output into `mix` (or drops them,
  // with no `mix`) and gives back the slots of every submitted frame now
  // fully drained.
  size_t MixInto(float* mix, size_t frames) {
    const size_t take = std::min(frames, queued_frames());
    if (mix) {
      for (size_t i = 0; i < take * 2; ++i) {
        mix[i] += ring_[i] * volume_;
      }
    }
    ring_.erase(ring_.begin(), ring_.begin() + std::ptrdiff_t(take * 2));
    drained_ += take;
    while (!frame_ends_.empty() && frame_ends_.front() <= drained_) {
      frame_ends_.pop_front();
      semaphore_->Release(1, nullptr);
    }
    return take;
  }

 private:
  // Appends stereo_ to the ring at kSampleRate (a straight copy at 48 kHz;
  // linear between samples otherwise, the media player's 44.1 kHz songs).
  void Resample() {
    if (step_ == 1.0) {
      ring_.insert(ring_.end(), stereo_.begin(), stereo_.end());
      return;
    }
    // Position 0 is the last sample of the previous frame, so the line
    // between two frames is drawn too.
    const size_t count = channel_samples_;
    auto at = [&](size_t index, size_t channel) {
      return index ? stereo_[(index - 1) * 2 + channel] : last_[channel];
    };
    while (position_ < double(count)) {
      const size_t index = size_t(position_);
      const float t = float(position_ - double(index));
      for (size_t channel = 0; channel < 2; ++channel) {
        const float a = at(index, channel);
        const float b = at(index + 1, channel);
        ring_.push_back(a + (b - a) * t);
      }
      position_ += step_;
    }
    position_ -= double(count);
    last_[0] = stereo_[(count - 1) * 2];
    last_[1] = stereo_[(count - 1) * 2 + 1];
  }

  xe::threading::Semaphore* const semaphore_;
  const bool paced_;
  const bool guest_format_;
  const uint32_t channels_;
  const uint32_t channel_samples_;
  const double step_;
  std::vector<float> stereo_;

  bool registered_ = false;
  bool paused_ = false;
  float volume_ = 1.0f;
  std::deque<float> ring_;
  // Frames ever queued and ever drained, and where each submitted frame's
  // sound ends in that count.
  uint64_t queued_ = 0;
  uint64_t drained_ = 0;
  std::deque<uint64_t> frame_ends_;
  double position_ = 0.0;
  float last_[2] = {};
};

class System final : public apu::AudioSystem {
 public:
  explicit System(cpu::Processor* processor) : AudioSystem(processor) {}

  std::string name() const override { return "Emutastic"; }

  apu::AudioDriver* CreateDriver(xe::threading::Semaphore* semaphore,
                                 uint32_t frequency, uint32_t channels,
                                 bool need_format_conversion) override {
    // 5.1 in the guest's format, or the media player's mono and stereo.
    if (!frequency || !semaphore ||
        (need_format_conversion ? channels != 6
                                : channels != 1 && channels != 2)) {
      return nullptr;
    }
    return new Driver(semaphore, false, frequency, channels,
                      need_format_conversion);
  }

 protected:
  X_STATUS CreateDriver(size_t index, xe::threading::Semaphore* semaphore,
                        apu::AudioDriver** out_driver) override {
    assert_not_null(out_driver);
    auto driver =
        std::make_unique<Driver>(semaphore, true, kSampleRate,
                                 apu::AudioDriver::kFrameChannelsDefault, true);
    if (!driver->Initialize()) {
      return X_STATUS_UNSUCCESSFUL;
    }
    *out_driver = driver.release();
    return X_STATUS_SUCCESS;
  }
};

}  // namespace

std::unique_ptr<apu::AudioSystem> CreateSystem(cpu::Processor* processor) {
  return std::make_unique<System>(processor);
}

void Drain(retro_audio_sample_batch_t batch, size_t frames) {
  Mixer& mixer = GetMixer();
  size_t total;
  {
    std::lock_guard<std::mutex> lock(mixer.mutex);
    // The game's clients set the pace: the one with the least sound queued
    // (they're pumped together, so they differ by a frame at most).
    bool any_paced = false;
    size_t paced_queued = SIZE_MAX;
    for (const Driver* driver : mixer.drivers) {
      if (driver->paced() && driver->active() && driver->queued_frames()) {
        any_paced = true;
        paced_queued = std::min(paced_queued, driver->queued_frames());
      }
    }
    if (!any_paced) {
      paced_queued = 0;
    }
    if (!mixer.started && paced_queued >= kCushionFrames + frames) {
      mixer.started = true;
      mixer.level = double(paced_queued);
    }
    // Exactly a run's worth goes to the frontend: a frontend paced by its
    // sound queue, as Emutastic paces this core, runs as often as that sound
    // takes to play, so any other amount changes the frame rate it shows
    // (handing over everything queued made it run only as often as the
    // game's sound blocks arrive: every 43 ms for 2048-sample blocks, 23
    // frames a second). The ring's averaged level is held at the target by
    // playing it up to 0.5% faster or slower: slightly more or fewer of its
    // frames are resampled into the run (dynamic rate control). A backlog
    // after a long hitch is dropped.
    size_t take = 0;
    total = frames;
    bool resample = false;
    if (!any_paced) {
      // The game is quiet or stalled; the media player may still play.
      take = frames;
      if (mixer.started) {
        ++mixer.stats.underruns;
      }
    } else if (mixer.started) {
      if (paced_queued > kCushionFrames + frames + kBacklogFrames) {
        const size_t drop = paced_queued - kCushionFrames - frames;
        for (Driver* driver : mixer.drivers) {
          if (driver->paced() && driver->active()) {
            driver->MixInto(nullptr, drop);
          }
        }
        mixer.stats.dropped_frames += drop;
        paced_queued -= drop;
      }
      mixer.level += (double(paced_queued) - mixer.level) * kLevelSmoothing;
      const double error =
          (mixer.level - double(kTargetFrames)) / double(kTargetFrames);
      const double correction =
          std::clamp(error * 0.05, -kMaxRateCorrection, kMaxRateCorrection);
      const size_t want =
          size_t(std::lround(double(frames) * (1.0 + correction)));
      if (want != frames) {
        ++mixer.stats.resized_runs;
      }
      if (paced_queued >= want) {
        take = want;
        resample = want != frames;
      } else if (paced_queued >= frames) {
        take = frames;
      } else {
        // Ran dry: the rest of the run is silence.
        take = paced_queued;
        ++mixer.stats.underruns;
      }
    }
    mixer.mix.assign(std::max(take, total) * 2, 0.0f);
    size_t mixed = 0;
    for (Driver* driver : mixer.drivers) {
      if (driver->active() && (mixer.started || !driver->paced())) {
        const size_t n = driver->MixInto(mixer.mix.data(), take);
        if (driver->paced()) {
          mixed = std::max(mixed, n);
        }
      }
    }
    mixer.stats.drained_frames += total;
    mixer.stats.silent_frames += total - std::min(mixed, total);
    if (resample && take > 1 && total > 1) {
      // `take` frames into `total`, linearly; the first and last frames stay
      // where they are, so runs join without a step.
      mixer.resampled.resize(total * 2);
      const double step = double(take - 1) / double(total - 1);
      for (size_t i = 0; i < total; ++i) {
        const double at = double(i) * step;
        const size_t j = std::min(size_t(at), take - 2);
        const float t = float(at - double(j));
        for (size_t c = 0; c < 2; ++c) {
          const float a = mixer.mix[j * 2 + c], b = mixer.mix[(j + 1) * 2 + c];
          mixer.resampled[i * 2 + c] = a + (b - a) * t;
        }
      }
      mixer.mix.swap(mixer.resampled);
    }
    mixer.out.resize(total * 2);
    const bool mute = cvars::mute;
    for (size_t i = 0; i < total * 2; ++i) {
      const float sample = mute ? 0.0f : mixer.mix[i];
      mixer.out[i] =
          int16_t(std::lrint(std::clamp(sample, -1.0f, 1.0f) * 32767.0f));
    }
  }
  // Only the frontend's thread drains, so `out` stays put without the lock.
  if (batch) {
    const int16_t* data = mixer.out.data();
    while (total) {
      const size_t done = batch(data, total);
      if (!done) {
        break;
      }
      data += done * 2;
      total -= std::min(done, total);
    }
  }
}

Stats GetStats() {
  Mixer& mixer = GetMixer();
  std::lock_guard<std::mutex> lock(mixer.mutex);
  return mixer.stats;
}

void Reset() {
  Mixer& mixer = GetMixer();
  std::lock_guard<std::mutex> lock(mixer.mutex);
  mixer.started = false;
  mixer.level = 0.0;
  mixer.stats = Stats();
}

}  // namespace audio
}  // namespace libretro
}  // namespace xe
