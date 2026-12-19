/**
 ******************************************************************************
 * Xenia for Emutastic : Xbox 360 libretro core built on Xenia Canary         *
 ******************************************************************************
 * Copyright 2026 The Xenia for Emutastic authors. All rights reserved.       *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

// The libretro entry points. Phase 0: a stub that loads no game code. It
// accepts a game path, then hands the frontend a black 1280x720 frame and
// one frame's worth of silence per retro_run, so a frontend can exercise the
// whole load / run / unload cycle against it.

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "libretro/libretro.h"
#include "version.h"  // the core's own copy, see CMakeLists.txt

namespace {

constexpr unsigned kWidth = 1280;
constexpr unsigned kHeight = 720;
constexpr double kFps = 60.0;
constexpr double kSampleRate = 48000.0;
constexpr size_t kAudioFramesPerRun = 800;  // 48000 / 60

retro_environment_t environ_cb = nullptr;
retro_video_refresh_t video_cb = nullptr;
retro_audio_sample_batch_t audio_batch_cb = nullptr;
retro_input_poll_t input_poll_cb = nullptr;
retro_log_printf_t log_cb = nullptr;

std::string game_path;
std::vector<uint32_t> frame;
std::vector<int16_t> silence;

const char kLibraryVersion[] =
    "0.0.0 (" XE_BUILD_BRANCH "@" XE_BUILD_COMMIT_SHORT ")";

void Log(retro_log_level level, const char* format, ...) {
  char text[1024];
  va_list args;
  va_start(args, format);
  std::vsnprintf(text, sizeof(text), format, args);
  va_end(args);
  if (log_cb) {
    log_cb(level, "[Xenia] %s\n", text);
  } else {
    std::fprintf(stderr, "[Xenia] %s\n", text);
  }
}

}  // namespace

RETRO_API unsigned retro_api_version() { return RETRO_API_VERSION; }

RETRO_API void retro_set_environment(retro_environment_t cb) {
  environ_cb = cb;
  retro_log_callback logging{};
  if (environ_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &logging)) {
    log_cb = logging.log;
  }
}

RETRO_API void retro_set_video_refresh(retro_video_refresh_t cb) {
  video_cb = cb;
}
RETRO_API void retro_set_audio_sample(retro_audio_sample_t) {}
RETRO_API void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) {
  audio_batch_cb = cb;
}
RETRO_API void retro_set_input_poll(retro_input_poll_t cb) {
  input_poll_cb = cb;
}
RETRO_API void retro_set_input_state(retro_input_state_t) {}

RETRO_API void retro_init() {
  frame.assign(size_t(kWidth) * kHeight, 0xFF000000u);
  silence.assign(kAudioFramesPerRun * 2, 0);
}

RETRO_API void retro_deinit() {
  frame.clear();
  frame.shrink_to_fit();
  silence.clear();
  silence.shrink_to_fit();
  game_path.clear();
}

RETRO_API void retro_get_system_info(retro_system_info* info) {
  std::memset(info, 0, sizeof(*info));
  info->library_name = "Xenia for Emutastic";
  info->library_version = kLibraryVersion;
  info->valid_extensions = "iso|xex|zar";
  info->need_fullpath = true;
  info->block_extract = true;
}

RETRO_API void retro_get_system_av_info(retro_system_av_info* info) {
  std::memset(info, 0, sizeof(*info));
  info->geometry.base_width = kWidth;
  info->geometry.base_height = kHeight;
  info->geometry.max_width = kWidth;
  info->geometry.max_height = kHeight;
  info->geometry.aspect_ratio = 16.0f / 9.0f;
  info->timing.fps = kFps;
  info->timing.sample_rate = kSampleRate;
}

RETRO_API void retro_set_controller_port_device(unsigned, unsigned) {}

RETRO_API void retro_reset() {}

RETRO_API bool retro_load_game(const retro_game_info* game) {
  if (!game || !game->path) {
    Log(RETRO_LOG_ERROR, "No game given");
    return false;
  }
  retro_pixel_format format = RETRO_PIXEL_FORMAT_XRGB8888;
  if (!environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format)) {
    Log(RETRO_LOG_ERROR, "The frontend refused XRGB8888");
    return false;
  }
  game_path = game->path;
  Log(RETRO_LOG_INFO, "Loaded %s (stub core: no game code runs)",
      game_path.c_str());
  return true;
}

RETRO_API bool retro_load_game_special(unsigned, const retro_game_info*,
                                       size_t) {
  return false;
}

RETRO_API void retro_unload_game() { game_path.clear(); }

RETRO_API void retro_run() {
  if (input_poll_cb) {
    input_poll_cb();
  }
  if (video_cb) {
    video_cb(frame.data(), kWidth, kHeight, kWidth * sizeof(uint32_t));
  }
  if (audio_batch_cb) {
    audio_batch_cb(silence.data(), kAudioFramesPerRun);
  }
}

RETRO_API unsigned retro_get_region() { return RETRO_REGION_NTSC; }

// Xenia has no save states (PLAN D13).
RETRO_API size_t retro_serialize_size() { return 0; }
RETRO_API bool retro_serialize(void*, size_t) { return false; }
RETRO_API bool retro_unserialize(const void*, size_t) { return false; }

RETRO_API void retro_cheat_reset() {}
RETRO_API void retro_cheat_set(unsigned, bool, const char*) {}

RETRO_API void* retro_get_memory_data(unsigned) { return nullptr; }
RETRO_API size_t retro_get_memory_size(unsigned) { return 0; }
