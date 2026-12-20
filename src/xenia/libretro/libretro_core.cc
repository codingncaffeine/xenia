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
// its own threads. With the frontend's Vulkan (video.cc) the session starts
// once the frontend's device exists (context_reset) and retro_run hands over
// the guest's frames; without it the game runs with a black picture. There
// is no sound yet (phase 3).

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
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
#include "xenia/config.h"
#include "xenia/emulator.h"
#include "xenia/gpu/graphics_system.h"
#include "xenia/kernel/xam/profile_manager.h"
#include "xenia/libretro/audio.h"
#include "xenia/libretro/content.h"
#include "xenia/libretro/input.h"
#include "xenia/libretro/session.h"
#include "xenia/libretro/video.h"
#include "xenia/ui/imgui_crash_dialog.h"
#include "xenia/ui/vulkan/vulkan_provider.h"
#if XE_ARCH_AMD64
#include "xenia/base/platform_amd64.h"
#elif XE_ARCH_ARM64
#include "xenia/base/platform_arm64.h"
#endif
#include "version.h"  // the core's own copy, see CMakeLists.txt

DECLARE_path(log_file);
DECLARE_bool(log_to_stdout);
DECLARE_bool(headless);
DECLARE_int32(draw_resolution_scale_x);
DECLARE_int32(draw_resolution_scale_y);
DECLARE_int32(license_mask);

namespace {

constexpr unsigned kWidth = 1280;
constexpr unsigned kHeight = 720;
// The largest front buffer a game may use (1080p titles), per scale step.
constexpr unsigned kMaxWidth = 1920;
constexpr unsigned kMaxHeight = 1080;
constexpr unsigned kMaxScale = 3;
constexpr double kFps = 60.0;
constexpr size_t kAudioFramesPerRun = xe::libretro::audio::kSampleRate / 60;

retro_environment_t environ_cb = nullptr;
retro_video_refresh_t video_cb = nullptr;
retro_audio_sample_batch_t audio_batch_cb = nullptr;
retro_input_poll_t input_poll_cb = nullptr;
retro_input_state_t input_state_cb = nullptr;
retro_set_rumble_state_t rumble_cb = nullptr;
retro_log_printf_t log_cb = nullptr;

const char kOptionScale[] = "xenia_resolution_scale";
const char kOptionControllers[] = "xenia_controllers";
const char kOptionGuideChord[] = "xenia_guide_chord";
const char kOptionArcadeLicense[] = "xenia_arcade_license";
const char kOptionLanguage[] = "xenia_language";
// The console's languages, in XLanguage order (1 = English); the gap at 10
// is not a language.
const char* const kLanguages[] = {
    "English",
    "Japanese",
    "German",
    "French",
    "Spanish",
    "Italian",
    "Korean",
    "Traditional Chinese",
    "Portuguese",
    nullptr,
    "Polish",
    "Russian",
    "Swedish",
    "Turkish",
    "Norwegian",
    "Dutch",
    "Simplified Chinese",
};
const retro_variable kVariables[] = {
    {kOptionScale, "Internal resolution (next game); 1x|2x|3x"},
    {kOptionControllers, "Controllers connected; 1|2|3|4"},
    {kOptionGuideChord,
     "Guide button: hold Back + Start for a second; enabled|disabled"},
    {kOptionLanguage,
     "Console language (next game); English|Japanese|German|French|Spanish|"
     "Italian|Korean|Traditional Chinese|Portuguese|Polish|Russian|Swedish|"
     "Turkish|Norwegian|Dutch|Simplified Chinese"},
    {kOptionArcadeLicense,
     "Arcade games as the full version (next game); disabled|enabled"},
    {nullptr, nullptr},
};

std::vector<uint32_t> frame;

const char kLibraryVersion[] =
    "0.0.1 (" XE_BUILD_BRANCH "@" XE_BUILD_COMMIT_SHORT ")";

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
        case 'x':  // fatal: the emulator stops after it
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
      // Formatted here: a frontend's log callback may not support "%.*s"
      // (Emutastic printed the format itself).
      std::string text(line);
      log_cb(level_, "[Xenia] %s\n", text.c_str());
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

// The game data pack Emutastic installs beside the core (PLAN phase 10):
// per-game settings in Xenia's game config format, <TITLEID>.config.toml.
std::filesystem::path GameSettingsFolder() {
  const char* dir = nullptr;
  if (!environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &dir) || !dir ||
      !*dir) {
    return {};
  }
  return std::filesystem::absolute(std::filesystem::path(dir) / "xenia-data" /
                                   "settings");
}

std::filesystem::path storage_root;
// Player 1's profile name, from xfe_set_profile_name.
std::string profile_name;
std::unique_ptr<xe::libretro::Session> session;
bool logging_ready = false;

// Ends the game's emulator. The add-on installer may be using it: it waits
// for the install.
void EndSession() {
  std::lock_guard<std::mutex> guard(xe::libretro::content::Lock());
  xe::libretro::content::SetRunning(nullptr, {});
  session.reset();
  // The game's own settings end with it.
  config::UnloadGameConfig();
}
// The loaded game, started at context_reset when the picture is the
// frontend's Vulkan.
std::string game_path;
bool hw_video = false;
unsigned resolution_scale = 1;

void Message(const char* text) {
  retro_message message = {text, 600};
  environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
}

unsigned ScaleOption() {
  retro_variable variable = {kOptionScale, nullptr};
  if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &variable) && variable.value) {
    const int scale = std::atoi(variable.value);
    if (scale >= 1 && unsigned(scale) <= kMaxScale) {
      return unsigned(scale);
    }
  }
  return 1;
}

const char* OptionValue(const char* key) {
  retro_variable variable = {key, nullptr};
  if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE, &variable)) {
    return variable.value;
  }
  return nullptr;
}

// Read at load and whenever the frontend changes an option: plugging pads in
// and out works while the game runs.
xe::libretro::input::PollOptions input_options;

void ReadInputOptions() {
  if (const char* value = OptionValue(kOptionControllers)) {
    const int count = std::atoi(value);
    input_options.connected =
        unsigned(std::clamp(count, 1, int(xe::libretro::input::kPorts)));
  }
  if (const char* value = OptionValue(kOptionGuideChord)) {
    input_options.guide_chord = std::strcmp(value, "disabled") != 0;
  }
}

// The 360 pad's names for the RetroPad's inputs, on every port.
void SetInputDescriptors() {
  struct Name {
    unsigned device, index, id;
    const char* text;
  };
  static constexpr Name kNames[] = {
      {RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP, "D-Pad Up"},
      {RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN, "D-Pad Down"},
      {RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT, "D-Pad Left"},
      {RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "D-Pad Right"},
      {RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "A"},
      {RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "B"},
      {RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y, "X"},
      {RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X, "Y"},
      {RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L, "Left Bumper"},
      {RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R, "Right Bumper"},
      {RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2, "Left Trigger"},
      {RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2, "Right Trigger"},
      {RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3, "Left Stick Press"},
      {RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3, "Right Stick Press"},
      {RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Back"},
      {RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Start"},
      {RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT,
       RETRO_DEVICE_ID_ANALOG_X, "Left Stick X"},
      {RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT,
       RETRO_DEVICE_ID_ANALOG_Y, "Left Stick Y"},
      {RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT,
       RETRO_DEVICE_ID_ANALOG_X, "Right Stick X"},
      {RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT,
       RETRO_DEVICE_ID_ANALOG_Y, "Right Stick Y"},
  };
  constexpr size_t kTotal = xe::libretro::input::kPorts * std::size(kNames);
  static retro_input_descriptor descriptors[kTotal + 1] = {};
  size_t n = 0;
  for (unsigned port = 0; port < xe::libretro::input::kPorts; ++port) {
    for (const Name& name : kNames) {
      descriptors[n++] = {port, name.device, name.index, name.id, name.text};
    }
  }
  descriptors[n] = {};
  environ_cb(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, descriptors);
}

xe::libretro::SessionPaths Paths() {
  xe::libretro::SessionPaths paths;
  paths.storage_root = storage_root;
  paths.content_root = storage_root / "content";
  paths.cache_root = storage_root / "cache_host";
  return paths;
}

bool StartSession(std::unique_ptr<xe::ui::vulkan::VulkanProvider> provider) {
  std::string error;
  cvars::draw_resolution_scale_x = int32_t(resolution_scale);
  cvars::draw_resolution_scale_y = int32_t(resolution_scale);
  // Arcade games ask for their license as they start: the full version's is
  // the first license bit (Xenia's license_mask 1), none (the default) means
  // the trial.
  const char* license = OptionValue(kOptionArcadeLicense);
  cvars::license_mask = license && std::strcmp(license, "enabled") == 0 ? 1 : 0;
  // Without a pack the folder does not exist and no game config is read.
  config::SetGameConfigFolder(GameSettingsFolder());
  xe::libretro::audio::Reset();
  xe::libretro::input::Reset(rumble_cb);
  xe::libretro::SessionSettings settings;
  settings.profile_name = profile_name;
  if (const char* language = OptionValue(kOptionLanguage)) {
    for (size_t i = 0; i < std::size(kLanguages); ++i) {
      if (kLanguages[i] && std::strcmp(kLanguages[i], language) == 0) {
        settings.language = uint32_t(i + 1);
      }
    }
  }
  {
    // One emulator at a time: the installer's goes first.
    std::lock_guard<std::mutex> guard(xe::libretro::content::Lock());
    xe::libretro::content::CloseIdle();
    session = xe::libretro::Session::Start(Paths(), game_path, settings,
                                           std::move(provider), error);
    if (session) {
      xe::libretro::content::SetRunning(session->emulator(), storage_root);
    }
  }
  if (!session) {
    Log(RETRO_LOG_ERROR, "Could not start %s: %s", game_path.c_str(),
        error.c_str());
    return false;
  }
  Log(RETRO_LOG_INFO, "Started %s (%s)", game_path.c_str(),
      hw_video ? "Vulkan" : "no picture");
  return true;
}

// The frontend's device is ready: the game starts on it.
void OnContextReset() {
  if (session || game_path.empty()) {
    return;
  }
  auto provider = xe::libretro::video::TakeProvider();
  if (!provider) {
    Message("Xenia: no Vulkan device the emulator can use");
    return;
  }
  if (!StartSession(std::move(provider))) {
    Message("Xenia: the game could not start (see the log)");
  }
}

// The frontend takes its device away while the game runs: the emulator
// cannot outlive it. The next context_reset starts the game again.
void OnContextDestroy() {
  if (session) {
    Log(RETRO_LOG_WARN,
        "The frontend took its Vulkan device away; the game stops");
    EndSession();
  }
}

}  // namespace

RETRO_API unsigned retro_api_version() { return RETRO_API_VERSION; }

// Player 1's profile name (the gamertag games show), used from the next game
// on: that profile is signed in, made when there is no profile yet, or player
// 1's profile is renamed to it. 1-15 letters, digits and single spaces,
// starting with a letter; anything else is refused (false). Empty or null
// clears it. Frontends call it before retro_load_game.
// The gamertag in a profile's Account file (in a Xenia content folder:
// <xuid>/FFFE07D1/00010000/<xuid>/Account), for frontends that import
// profiles from a standalone Xenia. Written as UTF-8 with a terminating NUL
// into `out`; false when the file cannot be read or decrypted, or `out` is
// too small. Needs no game and no retro_init.
extern "C" RETRO_API bool xfe_account_gamertag(const char* account_path,
                                               char* out, size_t out_size) {
  if (!account_path || !out || !out_size) {
    return false;
  }
  std::ifstream file(
      std::filesystem::path(reinterpret_cast<const char8_t*>(account_path)),
      std::ios::binary);
  std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)),
                            std::istreambuf_iterator<char>());
  if (data.size() < sizeof(xe::kernel::xam::X_XAMACCOUNTINFO) + 0x18) {
    return false;
  }
  xe::kernel::xam::X_XAMACCOUNTINFO account{};
  // Retail consoles' key first, then the development kits', as Xenia does.
  if (!xe::kernel::xam::ProfileManager::DecryptAccountFile(data.data(),
                                                           &account) &&
      !xe::kernel::xam::ProfileManager::DecryptAccountFile(data.data(),
                                                           &account, true)) {
    return false;
  }
  const std::string gamertag = account.GetGamertagString();
  if (gamertag.size() + 1 > out_size) {
    return false;
  }
  std::memcpy(out, gamertag.c_str(), gamertag.size() + 1);
  return true;
}

extern "C" RETRO_API bool xfe_set_profile_name(const char* name) {
  const std::string value = name ? name : "";
  if (!value.empty() &&
      !xe::kernel::xam::ProfileManager::IsGamertagValid(value)) {
    Log(RETRO_LOG_WARN, "Refused the profile name \"%s\"", value.c_str());
    return false;
  }
  profile_name = value;
  return true;
}

RETRO_API void retro_set_environment(retro_environment_t cb) {
  environ_cb = cb;
  retro_log_callback logging{};
  if (environ_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &logging)) {
    log_cb = logging.log;
  }
  environ_cb(RETRO_ENVIRONMENT_SET_VARIABLES,
             const_cast<retro_variable*>(kVariables));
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
RETRO_API void retro_set_input_state(retro_input_state_t cb) {
  input_state_cb = cb;
}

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
  // A fatal error ends the process right after this (Xenia cannot go on). The
  // reason goes to the frontend's log, marked so a frontend can find it, and
  // Xenia shows no dialog of its own: the frontend owns the user interface.
  xe::SetFatalErrorHandler([](std::string_view message) {
    std::string reason(message);
    if (session) {
      // The session's crash report (title, GPU, driver) is logged first; a
      // fatal error without one gets it here.
      if (!session->crash_reported() && session->emulator()) {
        xe::ui::CrashReport report;
        report.heading = "A fatal error occurred";
        report.details.emplace_back("Error", reason);
        session->emulator()->ShowNativeCrashDialog(std::move(report));
      }
      if (std::string plain = session->fatal_reason(); !plain.empty()) {
        XELOGE("Xenia for Emutastic: fatal error: {}", reason);
        reason = std::move(plain);
      }
    }
    Log(RETRO_LOG_ERROR, "Fatal error: %s", reason.c_str());
    return true;
  });
  logging_ready = true;
  frame.assign(size_t(kWidth) * kHeight, 0xFF000000u);
}

RETRO_API void retro_deinit() {
  xe::libretro::video::Release();
  EndSession();
  {
    std::lock_guard<std::mutex> guard(xe::libretro::content::Lock());
    xe::libretro::content::CloseIdle();
  }
  xe::libretro::video::Reset();
  xe::SetFatalErrorHandler(nullptr);
  if (logging_ready) {
    xe::ShutdownLogging();
    logging_ready = false;
  }
  frame.clear();
  frame.shrink_to_fit();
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
  info->geometry.max_width = hw_video ? kMaxWidth * resolution_scale : kWidth;
  info->geometry.max_height =
      hw_video ? kMaxHeight * resolution_scale : kHeight;
  info->geometry.aspect_ratio = 16.0f / 9.0f;
  info->timing.fps = kFps;
  info->timing.sample_rate = xe::libretro::audio::kSampleRate;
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
  EndSession();
  game_path = game->path;
  resolution_scale = ScaleOption();
  ReadInputOptions();
  SetInputDescriptors();
  retro_rumble_interface rumble{};
  rumble_cb = environ_cb(RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE, &rumble)
                  ? rumble.set_rumble_state
                  : nullptr;
  xe::libretro::video::Callbacks callbacks;
  callbacks.environment = environ_cb;
  callbacks.refresh = video_cb;
  callbacks.log = log_cb;
  callbacks.on_context_reset = OnContextReset;
  callbacks.on_context_destroy = OnContextDestroy;
  hw_video = xe::libretro::video::Offer(callbacks);
  if (hw_video) {
    // The game starts once the frontend's device exists (context_reset).
    Log(RETRO_LOG_INFO, "Vulkan picture, %ux internal resolution",
        resolution_scale);
    return true;
  }
  Log(RETRO_LOG_WARN, "The frontend has no Vulkan: the game runs unseen");
  if (!StartSession(nullptr)) {
    game_path.clear();
    return false;
  }
  return true;
}

RETRO_API bool retro_load_game_special(unsigned, const retro_game_info*,
                                       size_t) {
  return false;
}

// How the game's sound kept time, for the log: the guest should hand over
// 48,000 samples per second.
void LogAudio() {
  const xe::libretro::audio::Stats stats = xe::libretro::audio::GetStats();
  if (!stats.guest_frames) {
    Log(RETRO_LOG_INFO, "Audio: the game made no sound");
    return;
  }
  const double samples = double(stats.guest_frames) * 256.0;
  const double rate =
      stats.guest_span_ms > 0.0 ? samples * 1000.0 / stats.guest_span_ms : 0.0;
  Log(RETRO_LOG_INFO,
      "Audio: %llu guest frames over %.0f ms (%.0f samples/s); %llu frames "
      "drained, %llu of them silence, %llu underruns, %llu runs resized, "
      "%llu frames dropped",
      (unsigned long long)stats.guest_frames, stats.guest_span_ms, rate,
      (unsigned long long)stats.drained_frames,
      (unsigned long long)stats.silent_frames,
      (unsigned long long)stats.underruns,
      (unsigned long long)stats.resized_runs,
      (unsigned long long)stats.dropped_frames);
}

RETRO_API void retro_unload_game() {
  if (session) {
    LogAudio();
  }
  // The core's images go first: they keep guest output images (and so Xenia's
  // device) referenced.
  xe::libretro::video::Release();
  EndSession();
  xe::libretro::video::Reset();
  // No motor is left running after the game.
  xe::libretro::input::Reset(rumble_cb);
  game_path.clear();
#if defined(__GLIBC__)
  // A session frees a few hundred megabytes; give them back to the system
  // instead of keeping them in the allocator while Emutastic runs on.
  malloc_trim(0);
#endif
}

// Test switch: XFE_FATAL_AT_FRAME=N raises a fatal error at the game's N-th
// frame, the way Xenia stops on an error it cannot recover from, so a
// frontend's handling of it can be checked. N:gpu reports a lost graphics
// device instead, through the path a real one takes.
unsigned long FatalTestFrame() {
  static const unsigned long frame = [] {
    const char* value = std::getenv("XFE_FATAL_AT_FRAME");
    return value ? std::strtoul(value, nullptr, 10) : 0ul;
  }();
  return frame;
}
bool FatalTestIsGpuLoss() {
  const char* value = std::getenv("XFE_FATAL_AT_FRAME");
  return value && std::strstr(value, ":gpu");
}

// Shows `text` in the frontend's message area for `duration_ms`
// (SET_MESSAGE_EXT, or SET_MESSAGE when the frontend only has that).
void SendFrontendMessage(const char* text, unsigned duration_ms,
                         unsigned priority) {
  unsigned version = 0;
  if (environ_cb(RETRO_ENVIRONMENT_GET_MESSAGE_INTERFACE_VERSION, &version) &&
      version >= 1) {
    retro_message_ext message{};
    message.msg = text;
    message.duration = duration_ms;
    message.priority = priority;
    message.level = RETRO_LOG_INFO;
    message.target = RETRO_MESSAGE_TARGET_OSD;
    message.type = RETRO_MESSAGE_TYPE_NOTIFICATION;
    message.progress = -1;
    environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE_EXT, &message);
  } else {
    retro_message message{text, std::max(1u, duration_ms * 60 / 1000)};
    environ_cb(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
  }
}

// "Building shader cache..." in the frontend's message area while Xenia loads
// the stored shaders or creates new ones for more than half a second (two
// checks in a row; a short burst mid-game would only flicker). Re-sent while
// it lasts, so it goes about a second after the building ends.
void ShaderNotice() {
  static unsigned runs = 0;
  static unsigned building_checks = 0;
  if (++runs % 15 != 0) {
    return;
  }
  building_checks = session->BuildingShaders() ? building_checks + 1 : 0;
  if (building_checks < 2) {
    return;
  }
  SendFrontendMessage("Building shader cache...", 1000, 1);
}

// Achievement unlocks (PLAN D14) and crash notices, above the shader notice.
void SendNotifications() {
  for (const xe::libretro::Notification& notification :
       session->TakeNotifications()) {
    SendFrontendMessage(notification.text.c_str(), notification.duration_ms,
                        notification.priority);
  }
}

// Test switch: XFE_ACHIEVEMENT_AT_FRAME=N unlocks the title's first locked
// achievement at the N-th frame, so the notification path can be checked
// without playing to one.
unsigned long AchievementTestFrame() {
  static const unsigned long frame = [] {
    const char* value = std::getenv("XFE_ACHIEVEMENT_AT_FRAME");
    return value ? std::strtoul(value, nullptr, 10) : 0ul;
  }();
  return frame;
}

RETRO_API void retro_run() {
  static unsigned long frames_run = 0;
  if (FatalTestFrame() && ++frames_run == FatalTestFrame()) {
    if (FatalTestIsGpuLoss() && session && session->emulator() &&
        session->emulator()->graphics_system()) {
      session->emulator()->graphics_system()->OnHostGpuLossFromAnyThread(
          false, "test (XFE_FATAL_AT_FRAME)");
    }
    xe::FatalError("Test fatal error (XFE_FATAL_AT_FRAME)");
  }
  if (input_poll_cb) {
    input_poll_cb();
  }
  bool options_changed = false;
  if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &options_changed) &&
      options_changed) {
    ReadInputOptions();
  }
  if (session) {
    session->Ran();
    static unsigned long session_frames = 0;
    if (AchievementTestFrame() && ++session_frames == AchievementTestFrame()) {
      session->EarnFirstLockedAchievement();
    }
    ShaderNotice();
    SendNotifications();
  }
  xe::libretro::input::Poll(input_state_cb, rumble_cb, input_options);
  if (hw_video) {
    xe::libretro::video::Frame(session ? session->presenter() : nullptr, kFps);
  } else if (video_cb) {
    video_cb(frame.data(), kWidth, kHeight, kWidth * sizeof(uint32_t));
  }
  xe::libretro::audio::Drain(audio_batch_cb, kAudioFramesPerRun);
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
