/**
 ******************************************************************************
 * Xenia for Emutastic : Xbox 360 libretro core built on Xenia Canary         *
 ******************************************************************************
 * Copyright 2026 The Xenia for Emutastic authors. All rights reserved.       *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

// The libretro entry points. Each loaded game is a Session: a whole Xenia
// emulator built for it and destroyed when it is unloaded. The guest runs on
// its own threads; there is no picture or sound yet (phase 1), so retro_run
// hands the frontend a black frame and silence.

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#if defined(__GLIBC__)
#include <malloc.h>
#endif

#include "libretro/libretro.h"
#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/platform.h"
#include "xenia/libretro/session.h"
#if XE_ARCH_AMD64
#include "xenia/base/platform_amd64.h"
#elif XE_ARCH_ARM64
#include "xenia/base/platform_arm64.h"
#endif
#include "version.h"  // the core's own copy, see CMakeLists.txt

DECLARE_path(log_file);
DECLARE_bool(log_to_stdout);
DECLARE_bool(headless);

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

// Xenia's log into the frontend's log. Xenia hands a line over in pieces
// (its prefix, then the text), so whole lines are assembled first. A line's
// prefix starts with its level: '!' error, 'w' warning, 'i' info, others
// debug; lines without a prefix continue the previous line's block.
class RetroLogSink final : public xe::LogSink {
 public:
  void Write(const char* buf, size_t size) override {
    std::lock_guard<std::mutex> lock(mutex_);
    pending_.append(buf, size);
    size_t start = 0;
    for (size_t end; (end = pending_.find('\n', start)) != std::string::npos;
         start = end + 1) {
      if (end > start) {
        Emit(std::string_view(pending_).substr(start, end - start));
      }
    }
    pending_.erase(0, start);
  }
  void Flush() override {}

 private:
  void Emit(std::string_view line) {
    if (line.size() > 2 && line[1] == '>') {
      switch (line[0]) {
        case '!':
          level_ = RETRO_LOG_ERROR;
          break;
        case 'w':
          level_ = RETRO_LOG_WARN;
          break;
        case 'i':
          level_ = RETRO_LOG_INFO;
          break;
        default:
          level_ = RETRO_LOG_DEBUG;
          break;
      }
    }
    if (log_cb) {
      log_cb(level_, "[Xenia] %.*s\n", int(line.size()), line.data());
    }
  }

  std::mutex mutex_;
  std::string pending_;
  retro_log_level level_ = RETRO_LOG_INFO;
};

// Where the core keeps Xenia's data: <frontend save folder>/xbox360 (PLAN
// D10), else <system folder>/xbox360.
std::filesystem::path StorageRoot() {
  const char* dir = nullptr;
  if (!environ_cb(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &dir) || !dir ||
      !*dir) {
    environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &dir);
  }
  std::filesystem::path root = dir && *dir ? dir : ".";
  return std::filesystem::absolute(root / "xbox360");
}

std::filesystem::path storage_root;
std::unique_ptr<xe::libretro::Session> session;
bool logging_ready = false;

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
#if XE_ARCH_AMD64
  xe::amd64::InitFeatureFlags();
#elif XE_ARCH_ARM64
  xe::arm64::InitFeatureFlags();
#endif
  storage_root = StorageRoot();
  std::error_code ec;
  std::filesystem::create_directories(storage_root, ec);
  cvars::log_file = storage_root / "xenia.log";
  cvars::log_to_stdout = false;
  // Xenia's own dialogs need its window; without one, the guest's prompts
  // get their default answers.
  cvars::headless = true;
  xe::InitializeLogging("xenia_emutastic");
  xe::AddLogSink(std::make_unique<RetroLogSink>());
  logging_ready = true;
  frame.assign(size_t(kWidth) * kHeight, 0xFF000000u);
  silence.assign(kAudioFramesPerRun * 2, 0);
}

RETRO_API void retro_deinit() {
  session.reset();
  if (logging_ready) {
    xe::ShutdownLogging();
    logging_ready = false;
  }
  frame.clear();
  frame.shrink_to_fit();
  silence.clear();
  silence.shrink_to_fit();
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
  session.reset();
  xe::libretro::SessionPaths paths;
  paths.storage_root = storage_root;
  paths.content_root = storage_root / "content";
  paths.cache_root = storage_root / "cache_host";
  std::string error;
  session = xe::libretro::Session::Start(paths, game->path, error);
  if (!session) {
    Log(RETRO_LOG_ERROR, "Could not start %s: %s", game->path, error.c_str());
    return false;
  }
  Log(RETRO_LOG_INFO, "Started %s", game->path);
  return true;
}

RETRO_API bool retro_load_game_special(unsigned, const retro_game_info*,
                                       size_t) {
  return false;
}

RETRO_API void retro_unload_game() {
  session.reset();
#if defined(__GLIBC__)
  // A session frees a few hundred megabytes; give them back to the system
  // instead of keeping them in the allocator while Emutastic runs on.
  malloc_trim(0);
#endif
}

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
