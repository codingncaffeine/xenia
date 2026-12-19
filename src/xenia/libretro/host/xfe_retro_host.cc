/**
 ******************************************************************************
 * Xenia for Emutastic : Xbox 360 libretro core built on Xenia Canary         *
 ******************************************************************************
 * Copyright 2026 The Xenia for Emutastic authors. All rights reserved.       *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

// xfe-retro-host: a headless libretro frontend that drives the core the way
// Emutastic does, for tests. Ported from Midway Verdant's mv-retro-host.
//
//   xfe-retro-host CORE SYSTEM_DIR [GAME ...] [options]
//
// Each round loads every GAME in turn, runs it for --frames frames and
// unloads it; with no GAME the core is only initialized and asked for its
// info. After each unload the host prints the process's thread count and
// memory, so teardown leaks show up between rounds.
//
// Options:
//   --frames N             frames per game (default 600)
//   --rounds N             rounds over the game list (default 1)
//   --reload-lib           unload and reload the core library between games
//   --check-teardown       exit 1 if a round ends with more threads than the
//                          process had before the first game
//   --png-every K DIR      save every K-th frame as
//                          DIR/<game>-r<round>-NNNNNN.png
//   --press [pN:]INPUT[=V]@A-B
//                          hold INPUT on pad N (default 1) from frame A to
//                          frame B: a button (a, b, ..., l2, r2: =V is its
//                          analog value, 0-32767) or a stick axis (lx, ly,
//                          rx, ry: =V required, -32768-32767)
// The core's rumble changes are printed ("rumble: frame F port P ...").
//   --option KEY=VALUE     a core option's value
//   --option@F KEY=VALUE   change an option before frame F
//   --reset@F              retro_reset before frame F
//   --stall@F MS           no retro_run for MS milliseconds before frame F
//                          (F = --frames: after the last frame, before the
//                          unload), as a frontend's open menu does
//   --profile NAME         player 1's profile name (xfe_set_profile_name)
//   --install@F PACKAGE    install an add-on package with xfe_content_install
//                          on its own thread, started before frame F, into
//                          the core's storage folder (SYSTEM_DIR/xbox360);
//                          F past --frames: before the game, with no game
//                          running (exit 1 if it fails)
//   --wav FILE             the last game's audio as a 48 kHz stereo WAV
//   --realtime             no faster than the core's frame rate
//   --pace-audio           pace runs as Emutastic paces this core: a modeled
//                          sound device plays the core's sound in real time,
//                          and the next run waits until its queue is back at
//                          the setpoint and a frame period has passed; the
//                          frame rate printed is then the one Emutastic shows
//   --dump-maps DIR        copy /proc/self/smaps to DIR after each unload
//   --no-hw-video          decline the core's Vulkan hardware rendering
//   --validate             Vulkan validation layer on; exit 1 on any error
// The core's Vulkan frames are taken as Emutastic for Linux takes them
// (hw_vulkan.cc); each saved picture prints its mean brightness.
// Buttons: a b x y l r l2 r2 l3 r3 start select up down left right.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#include <sys/prctl.h>
#endif
#if defined(__GLIBC__)
#include <malloc.h>
#endif

#include "libretro/libretro.h"
#include "xenia/libretro/host/hw_vulkan.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb/stb_image_write.h"

namespace {

// ---- Library loading -------------------------------------------------------

#if defined(_WIN32)
using Library = HMODULE;
Library OpenLibrary(const char* path) { return LoadLibraryA(path); }
void* LibrarySymbol(Library lib, const char* name) {
  return reinterpret_cast<void*>(GetProcAddress(lib, name));
}
void CloseLibrary(Library lib) { FreeLibrary(lib); }
std::string LibraryError() {
  return "LoadLibrary error " + std::to_string(GetLastError());
}
#else
using Library = void*;
Library OpenLibrary(const char* path) {
  return dlopen(path, RTLD_NOW | RTLD_LOCAL);
}
void* LibrarySymbol(Library lib, const char* name) { return dlsym(lib, name); }
void CloseLibrary(Library lib) { dlclose(lib); }
std::string LibraryError() {
  const char* error = dlerror();
  return error ? error : "unknown error";
}
#endif

struct Core {
  Library lib = nullptr;
  void (*set_environment)(retro_environment_t) = nullptr;
  void (*set_video_refresh)(retro_video_refresh_t) = nullptr;
  void (*set_audio_sample)(retro_audio_sample_t) = nullptr;
  void (*set_audio_sample_batch)(retro_audio_sample_batch_t) = nullptr;
  void (*set_input_poll)(retro_input_poll_t) = nullptr;
  void (*set_input_state)(retro_input_state_t) = nullptr;
  void (*init)() = nullptr;
  void (*deinit)() = nullptr;
  void (*get_system_info)(retro_system_info*) = nullptr;
  void (*get_system_av_info)(retro_system_av_info*) = nullptr;
  bool (*load_game)(const retro_game_info*) = nullptr;
  void (*unload_game)() = nullptr;
  void (*run)() = nullptr;
  void (*reset)() = nullptr;
};

template <typename T>
bool Resolve(Library lib, const char* name, T& out) {
  out = reinterpret_cast<T>(LibrarySymbol(lib, name));
  if (!out) {
    std::fprintf(stderr, "xfe-retro-host: the core has no %s\n", name);
  }
  return out != nullptr;
}

// ---- Frontend state --------------------------------------------------------

std::string system_dir;
std::string profile_name;                           // --profile
std::vector<std::pair<unsigned, unsigned>> stalls;  // --stall@F MS
std::string save_dir;

// --install@F: add-ons installed while the game runs, as a frontend's add-on
// manager does from its own thread.
typedef void (*ContentProgress)(uint64_t done, uint64_t total, void* user);
typedef uint32_t (*ContentInstall)(const char*, const char*, ContentProgress,
                                   void*, char*, size_t, char*, size_t);
typedef void (*ContentClose)();
std::vector<std::pair<unsigned, std::string>> installs;
std::atomic<bool> install_failed{false};

void PrintProgress(uint64_t done, uint64_t total, void* user) {
  auto* last = static_cast<uint64_t*>(user);
  if (done == total || done >= *last + total / 4) {
    std::printf("  install progress %llu / %llu\n", (unsigned long long)done,
                (unsigned long long)total);
    *last = done;
  }
}

bool InstallPackage(ContentInstall install, const std::string& package) {
  char where[4096], why[512];
  uint64_t last = 0;
  const auto t0 = std::chrono::steady_clock::now();
  const uint32_t result =
      install((save_dir + "/xbox360").c_str(), package.c_str(), PrintProgress,
              &last, where, sizeof(where), why, sizeof(why));
  const double secs =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
          .count();
  if (result) {
    std::printf("install %s: failed %08X in %.2f s: %s\n", package.c_str(),
                result, secs, why);
    return false;
  }
  std::printf("install %s: installed in %.2f s at %s\n", package.c_str(), secs,
              where);
  return true;
}
std::vector<uint8_t> last_frame;
unsigned last_w = 0, last_h = 0;
size_t last_pitch = 0;
unsigned pixel_format = RETRO_PIXEL_FORMAT_0RGB1555;
uint64_t video_calls = 0, dupe_frames = 0;
uint64_t audio_frames = 0, audio_nonzero = 0;
// --pace-audio: the modeled sound device's queue, in sample frames.
bool pace_audio = false;
double device_queue = 0.0;
std::vector<int16_t> wav_samples;
bool keep_wav = false;

struct Press {
  unsigned port;
  bool axis;  // id is RETRO_DEVICE_ID_ANALOG_X/Y, index is the stick
  unsigned index;
  unsigned id;
  int value;  // a button's analog value, or the axis's
  unsigned from, to;
};
std::vector<Press> presses;
std::vector<std::pair<std::string, std::string>> options;
bool options_changed = false;
unsigned current_frame = 0;
bool hw_allowed = true;
bool read_back_this_frame = false;
uint64_t hw_frames = 0;
std::vector<uint8_t> hw_rgba;

void CoreLog(retro_log_level level, const char* format, ...) {
  static const char* kLevels[] = {"debug", "info", "warn", "error"};
  std::fprintf(stderr,
               "core %s: ", level <= RETRO_LOG_ERROR ? kLevels[level] : "?");
  va_list args;
  va_start(args, format);
  std::vfprintf(stderr, format, args);
  va_end(args);
}

bool SetRumble(unsigned port, retro_rumble_effect effect, uint16_t strength);

bool Environment(unsigned cmd, void* data) {
  switch (cmd) {
    case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
      *static_cast<const char**>(data) = system_dir.c_str();
      return true;
    case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
      *static_cast<const char**>(data) = save_dir.c_str();
      return true;
    case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
      pixel_format = *static_cast<const unsigned*>(data);
      return pixel_format == RETRO_PIXEL_FORMAT_XRGB8888;
    case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
      static_cast<retro_log_callback*>(data)->log = CoreLog;
      return true;
    case RETRO_ENVIRONMENT_SET_MESSAGE:
      std::fprintf(stderr, "core message: %s\n",
                   static_cast<const retro_message*>(data)->msg);
      return true;
    case RETRO_ENVIRONMENT_SET_MESSAGE_EXT:
      std::fprintf(stderr, "core message: %s\n",
                   static_cast<const retro_message_ext*>(data)->msg);
      return true;
    case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME:
    case RETRO_ENVIRONMENT_SET_VARIABLES:
    case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO:
    case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
      return true;
    case RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE:
      static_cast<retro_rumble_interface*>(data)->set_rumble_state = SetRumble;
      return true;
    case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
      *static_cast<bool*>(data) = options_changed;
      options_changed = false;
      return true;
    case RETRO_ENVIRONMENT_SET_HW_RENDER:
      return hw_allowed && hw_vulkan::OnSetHwRender(
                               static_cast<retro_hw_render_callback*>(data));
    case RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE:
      return hw_allowed && hw_vulkan::OnSetNegotiation(data);
    case RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE:
      return hw_vulkan::GetInterface(static_cast<const void**>(data));
    case RETRO_ENVIRONMENT_SET_GEOMETRY: {
      const auto* g = static_cast<const retro_game_geometry*>(data);
      std::printf("frame %u: geometry %ux%u, aspect %.4f\n", current_frame,
                  g->base_width, g->base_height, g->aspect_ratio);
      return true;
    }
    case RETRO_ENVIRONMENT_GET_VARIABLE: {
      auto* variable = static_cast<retro_variable*>(data);
      for (const auto& [key, value] : options) {
        if (key == variable->key) {
          variable->value = value.c_str();
          return true;
        }
      }
      variable->value = nullptr;
      return false;
    }
    default:
      return false;
  }
}

void Video(const void* data, unsigned width, unsigned height, size_t pitch) {
  ++video_calls;
  if (data == RETRO_HW_FRAME_BUFFER_VALID) {
    if (!hw_vulkan::Frame(width, height, read_back_this_frame, hw_rgba)) {
      ++dupe_frames;
      return;
    }
    ++hw_frames;
    if (read_back_this_frame) {
      // RGBA to the XRGB8888 rows the software path keeps (B, G, R, X).
      last_w = width;
      last_h = height;
      last_pitch = size_t(width) * 4;
      last_frame.resize(hw_rgba.size());
      for (size_t i = 0; i + 3 < hw_rgba.size(); i += 4) {
        last_frame[i] = hw_rgba[i + 2];
        last_frame[i + 1] = hw_rgba[i + 1];
        last_frame[i + 2] = hw_rgba[i];
        last_frame[i + 3] = 0xFF;
      }
    }
    return;
  }
  if (!data) {
    ++dupe_frames;
    return;
  }
  last_w = width;
  last_h = height;
  last_pitch = pitch;
  const auto* bytes = static_cast<const uint8_t*>(data);
  last_frame.assign(bytes, bytes + pitch * height);
}

size_t AudioBatch(const int16_t* data, size_t frames) {
  audio_frames += frames;
  device_queue += double(frames);
  for (size_t i = 0; i < frames * 2; ++i) {
    audio_nonzero += data[i] != 0;
  }
  if (keep_wav) {
    wav_samples.insert(wav_samples.end(), data, data + frames * 2);
  }
  return frames;
}

void AudioSample(int16_t left, int16_t right) {
  const int16_t pair[2] = {left, right};
  AudioBatch(pair, 1);
}

void InputPoll() {}

int16_t InputState(unsigned port, unsigned device, unsigned index,
                   unsigned id) {
  for (const Press& press : presses) {
    if (press.port != port || current_frame < press.from ||
        current_frame > press.to) {
      continue;
    }
    if (press.axis) {
      if (device == RETRO_DEVICE_ANALOG && index == press.index &&
          id == press.id) {
        return int16_t(press.value);
      }
    } else if (id == press.id) {
      if (device == RETRO_DEVICE_JOYPAD) {
        return 1;
      }
      if (device == RETRO_DEVICE_ANALOG &&
          index == RETRO_DEVICE_INDEX_ANALOG_BUTTON) {
        return int16_t(press.value);
      }
    }
  }
  return 0;
}

bool SetRumble(unsigned port, retro_rumble_effect effect, uint16_t strength) {
  std::printf("rumble: frame %u port %u %s %u\n", current_frame, port + 1,
              effect == RETRO_RUMBLE_STRONG ? "strong" : "weak",
              unsigned(strength));
  return true;
}

unsigned ButtonId(const std::string& name);

// [pN:]NAME[=VALUE]@A-B, see the usage at the top.
bool ParsePress(const std::string& spec, Press& press) {
  std::string rest = spec;
  press.port = 0;
  if (rest.size() > 3 && rest[0] == 'p' && rest[2] == ':') {
    press.port = unsigned(rest[1] - '1');
    if (press.port > 3) {
      return false;
    }
    rest = rest.substr(3);
  }
  const auto at = rest.find('@');
  const auto dash = rest.find('-', at);
  if (at == std::string::npos || dash == std::string::npos) {
    return false;
  }
  std::string name = rest.substr(0, at);
  bool has_value = false;
  press.value = 0x7FFF;
  if (const auto eq = name.find('='); eq != std::string::npos) {
    press.value = std::atoi(name.c_str() + eq + 1);
    has_value = true;
    name.resize(eq);
  }
  static const std::pair<const char*, std::pair<unsigned, unsigned>> kAxes[] = {
      {"lx", {RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X}},
      {"ly", {RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y}},
      {"rx", {RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X}},
      {"ry", {RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y}}};
  press.axis = false;
  for (const auto& [n, axis] : kAxes) {
    if (name == n) {
      if (!has_value) {
        return false;
      }
      press.axis = true;
      press.index = axis.first;
      press.id = axis.second;
    }
  }
  if (!press.axis) {
    press.id = ButtonId(name);
    if (press.id == ~0u) {
      return false;
    }
  }
  press.from = unsigned(std::atoi(rest.c_str() + at + 1));
  press.to = unsigned(std::atoi(rest.c_str() + dash + 1));
  return true;
}

unsigned ButtonId(const std::string& name) {
  // a/b/x/y are the RetroPad's (SNES positions); xa/xb/xx/xy are the 360
  // pad's buttons, which the core maps from the opposite RetroPad ones.
  static const std::pair<const char*, unsigned> kNames[] = {
      {"xa", RETRO_DEVICE_ID_JOYPAD_B},
      {"xb", RETRO_DEVICE_ID_JOYPAD_A},
      {"xx", RETRO_DEVICE_ID_JOYPAD_Y},
      {"xy", RETRO_DEVICE_ID_JOYPAD_X},
      {"a", RETRO_DEVICE_ID_JOYPAD_A},
      {"b", RETRO_DEVICE_ID_JOYPAD_B},
      {"x", RETRO_DEVICE_ID_JOYPAD_X},
      {"y", RETRO_DEVICE_ID_JOYPAD_Y},
      {"l", RETRO_DEVICE_ID_JOYPAD_L},
      {"r", RETRO_DEVICE_ID_JOYPAD_R},
      {"l2", RETRO_DEVICE_ID_JOYPAD_L2},
      {"r2", RETRO_DEVICE_ID_JOYPAD_R2},
      {"l3", RETRO_DEVICE_ID_JOYPAD_L3},
      {"r3", RETRO_DEVICE_ID_JOYPAD_R3},
      {"start", RETRO_DEVICE_ID_JOYPAD_START},
      {"select", RETRO_DEVICE_ID_JOYPAD_SELECT},
      {"up", RETRO_DEVICE_ID_JOYPAD_UP},
      {"down", RETRO_DEVICE_ID_JOYPAD_DOWN},
      {"left", RETRO_DEVICE_ID_JOYPAD_LEFT},
      {"right", RETRO_DEVICE_ID_JOYPAD_RIGHT}};
  for (const auto& [n, id] : kNames) {
    if (name == n) {
      return id;
    }
  }
  return ~0u;
}

// The mean of the last frame's R, G and B, 0-255.
double MeanBrightness() {
  if (last_frame.empty()) {
    return -1.0;
  }
  uint64_t sum = 0;
  for (unsigned y = 0; y < last_h; ++y) {
    for (unsigned x = 0; x < last_w; ++x) {
      const uint8_t* s = &last_frame[y * last_pitch + x * 4];
      sum += unsigned(s[0]) + s[1] + s[2];
    }
  }
  return double(sum) / (3.0 * last_w * last_h);
}

bool SavePng(const std::filesystem::path& path) {
  if (last_frame.empty() || pixel_format != RETRO_PIXEL_FORMAT_XRGB8888) {
    return false;
  }
  std::vector<uint8_t> rgb(size_t(last_w) * last_h * 3);
  for (unsigned y = 0; y < last_h; ++y) {
    for (unsigned x = 0; x < last_w; ++x) {
      const uint8_t* s = &last_frame[y * last_pitch + x * 4];
      uint8_t* d = &rgb[(size_t(y) * last_w + x) * 3];
      d[0] = s[2];
      d[1] = s[1];
      d[2] = s[0];
    }
  }
  return stbi_write_png(path.string().c_str(), int(last_w), int(last_h), 3,
                        rgb.data(), int(last_w * 3)) != 0;
}

void WriteWav(const std::string& path) {
  std::ofstream out(path, std::ios::binary);
  auto le32 = [&](uint32_t v) {
    for (int i = 0; i < 4; ++i) {
      out.put(char(v >> (8 * i)));
    }
  };
  auto le16 = [&](uint16_t v) {
    out.put(char(v));
    out.put(char(v >> 8));
  };
  const uint32_t bytes = uint32_t(wav_samples.size() * 2);
  out.write("RIFF", 4);
  le32(36 + bytes);
  out.write("WAVEfmt ", 8);
  le32(16);
  le16(1);
  le16(2);
  le32(48000);
  le32(48000 * 4);
  le16(4);
  le16(16);
  out.write("data", 4);
  le32(bytes);
  out.write(reinterpret_cast<const char*>(wav_samples.data()), bytes);
}

// ---- Process report (teardown checks) --------------------------------------

struct ProcessReport {
  long threads = -1;
  long maps = -1;
  long vm_size_kb = -1;
  long vm_rss_kb = -1;
  long heap_in_use_kb = -1;  // allocated and not yet freed (glibc)
  long rss_anon_kb = -1, rss_file_kb = -1, rss_shmem_kb = -1;
};

ProcessReport ReadProcess() {
  ProcessReport report;
#if defined(__linux__)
  std::error_code ec;
  report.threads = 0;
  for (auto it = std::filesystem::directory_iterator("/proc/self/task", ec);
       !ec && it != std::filesystem::directory_iterator(); it.increment(ec)) {
    ++report.threads;
  }
  std::ifstream maps("/proc/self/maps");
  report.maps = 0;
  for (std::string line; std::getline(maps, line);) {
    ++report.maps;
  }
  std::ifstream status("/proc/self/status");
  for (std::string line; std::getline(status, line);) {
    if (line.rfind("VmSize:", 0) == 0) {
      report.vm_size_kb = std::atol(line.c_str() + 7);
    } else if (line.rfind("VmRSS:", 0) == 0) {
      report.vm_rss_kb = std::atol(line.c_str() + 6);
    } else if (line.rfind("RssAnon:", 0) == 0) {
      report.rss_anon_kb = std::atol(line.c_str() + 8);
    } else if (line.rfind("RssFile:", 0) == 0) {
      report.rss_file_kb = std::atol(line.c_str() + 8);
    } else if (line.rfind("RssShmem:", 0) == 0) {
      report.rss_shmem_kb = std::atol(line.c_str() + 9);
    }
  }
#endif
#if defined(__GLIBC__)
  report.heap_in_use_kb = long(mallinfo2().uordblks / 1024);
#endif
  return report;
}

void DumpMaps(const std::filesystem::path& path) {
#if defined(__linux__)
  std::error_code ec;
  std::filesystem::copy_file("/proc/self/smaps", path,
                             std::filesystem::copy_options::overwrite_existing,
                             ec);
  if (ec) {
    // procfs files report size 0, so copy them by reading.
    std::ifstream in("/proc/self/smaps");
    std::ofstream out(path);
    out << in.rdbuf();
  }
#endif
}

void PrintReport(const char* what, const ProcessReport& r) {
  std::printf(
      "%s: threads %ld, mappings %ld, VmSize %ld MB, VmRSS %ld MB (anon %ld, "
      "file %ld, shmem %ld), heap in use %ld KB\n",
      what, r.threads, r.maps, r.vm_size_kb < 0 ? -1 : r.vm_size_kb / 1024,
      r.vm_rss_kb < 0 ? -1 : r.vm_rss_kb / 1024,
      r.rss_anon_kb < 0 ? -1 : r.rss_anon_kb / 1024,
      r.rss_file_kb < 0 ? -1 : r.rss_file_kb / 1024,
      r.rss_shmem_kb < 0 ? -1 : r.rss_shmem_kb / 1024, r.heap_in_use_kb);
}

// ---- Core lifetime ---------------------------------------------------------

bool OpenCore(const std::string& path, Core& core) {
  core = Core{};
  std::fprintf(stderr, "xfe-retro-host: loading %s\n", path.c_str());
  core.lib = OpenLibrary(path.c_str());
  if (!core.lib) {
    std::fprintf(stderr, "xfe-retro-host: %s\n", LibraryError().c_str());
    return false;
  }
  bool ok = true;
  ok &= Resolve(core.lib, "retro_set_environment", core.set_environment);
  ok &= Resolve(core.lib, "retro_set_video_refresh", core.set_video_refresh);
  ok &= Resolve(core.lib, "retro_set_audio_sample", core.set_audio_sample);
  ok &= Resolve(core.lib, "retro_set_audio_sample_batch",
                core.set_audio_sample_batch);
  ok &= Resolve(core.lib, "retro_set_input_poll", core.set_input_poll);
  ok &= Resolve(core.lib, "retro_set_input_state", core.set_input_state);
  ok &= Resolve(core.lib, "retro_init", core.init);
  ok &= Resolve(core.lib, "retro_deinit", core.deinit);
  ok &= Resolve(core.lib, "retro_get_system_info", core.get_system_info);
  ok &= Resolve(core.lib, "retro_get_system_av_info", core.get_system_av_info);
  ok &= Resolve(core.lib, "retro_load_game", core.load_game);
  ok &= Resolve(core.lib, "retro_unload_game", core.unload_game);
  ok &= Resolve(core.lib, "retro_run", core.run);
  ok &= Resolve(core.lib, "retro_reset", core.reset);
  if (!ok) {
    return false;
  }
  core.set_environment(Environment);
  core.set_video_refresh(Video);
  core.set_audio_sample(AudioSample);
  core.set_audio_sample_batch(AudioBatch);
  core.set_input_poll(InputPoll);
  core.set_input_state(InputState);
  std::fprintf(stderr, "xfe-retro-host: retro_init\n");
  core.init();
  std::fprintf(stderr, "xfe-retro-host: retro_init returned\n");
  if (!profile_name.empty()) {
    using SetProfileName = bool (*)(const char*);
    auto set_profile_name = reinterpret_cast<SetProfileName>(
        LibrarySymbol(core.lib, "xfe_set_profile_name"));
    if (!set_profile_name) {
      std::fprintf(stderr,
                   "xfe-retro-host: the core has no xfe_set_profile_name\n");
      return false;
    }
    std::printf(
        "profile name \"%s\": %s\n", profile_name.c_str(),
        set_profile_name(profile_name.c_str()) ? "accepted" : "refused");
  }
  retro_system_info info{};
  core.get_system_info(&info);
  std::printf("core: %s %s, extensions %s\n", info.library_name,
              info.library_version, info.valid_extensions);
  return true;
}

void CloseCore(Core& core) {
  if (core.lib) {
    core.deinit();
    CloseLibrary(core.lib);
  }
  core = Core{};
}

}  // namespace

int main(int argc, char** argv) {
  // Line by line, so the output up to a crash is kept (Windows has no line
  // buffering: unbuffered there).
#if defined(_WIN32)
  std::setvbuf(stdout, nullptr, _IONBF, 0);
#else
  std::setvbuf(stdout, nullptr, _IOLBF, 0);
  // A profiler outside the process tree may attach (Yama allows only
  // ancestors by default).
  if (std::getenv("XFE_HOST_PTRACE_ANY")) {
    prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
  }
#endif
  if (argc < 3) {
    std::fprintf(
        stderr,
        "usage: xfe-retro-host CORE SYSTEM_DIR [GAME ...] [--frames "
        "N] [--rounds N] [--reload-lib] [--check-teardown] "
        "[--png-every K DIR] [--press [pN:]INPUT[=V]@A-B] [--option K=V] "
        "[--option@F K=V] [--reset@F] [--stall@F MS] [--profile NAME] "
        "[--install@F PACKAGE] [--wav "
        "FILE] "
        "[--realtime] "
        "[--dump-maps DIR] [--no-hw-video] [--validate]\n");
    return 2;
  }
  const std::string core_path = argv[1];
  system_dir = argv[2];
  save_dir = system_dir;
  std::vector<std::string> games;
  unsigned frames = 600, rounds = 1, png_every = 0;
  bool reload_lib = false, check_teardown = false, realtime = false;
  bool validate = false;
  std::filesystem::path png_dir, maps_dir;
  std::string wav_path;
  std::vector<unsigned> resets;
  std::vector<std::pair<unsigned, std::string>> option_changes;
  for (int i = 3; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--frames" && i + 1 < argc) {
      frames = unsigned(std::atoi(argv[++i]));
    } else if (a == "--rounds" && i + 1 < argc) {
      rounds = unsigned(std::max(1, std::atoi(argv[++i])));
    } else if (a == "--reload-lib") {
      reload_lib = true;
    } else if (a == "--check-teardown") {
      check_teardown = true;
    } else if (a == "--realtime") {
      realtime = true;
    } else if (a == "--pace-audio") {
      pace_audio = true;
    } else if (a == "--no-hw-video") {
      hw_allowed = false;
    } else if (a == "--validate") {
      validate = true;
    } else if (a == "--png-every" && i + 2 < argc) {
      png_every = unsigned(std::atoi(argv[++i]));
      png_dir = argv[++i];
    } else if (a == "--press" && i + 1 < argc) {
      const std::string spec = argv[++i];
      Press press{};
      if (!ParsePress(spec, press)) {
        std::fprintf(stderr, "xfe-retro-host: bad --press %s\n", spec.c_str());
        return 2;
      }
      presses.push_back(press);
    } else if (a.rfind("--option@", 0) == 0 && i + 1 < argc) {
      option_changes.emplace_back(unsigned(std::atoi(a.c_str() + 9)),
                                  argv[++i]);
    } else if (a == "--option" && i + 1 < argc) {
      const std::string kv = argv[++i];
      const auto eq = kv.find('=');
      if (eq != std::string::npos) {
        options.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
      }
    } else if (a.rfind("--stall@", 0) == 0 && i + 1 < argc) {
      stalls.emplace_back(unsigned(std::atoi(a.c_str() + 8)),
                          unsigned(std::atoi(argv[++i])));
    } else if (a.rfind("--install@", 0) == 0 && i + 1 < argc) {
      installs.emplace_back(unsigned(std::atoi(a.c_str() + 10)), argv[++i]);
    } else if (a.rfind("--reset@", 0) == 0) {
      resets.push_back(unsigned(std::atoi(a.c_str() + 8)));
    } else if (a == "--dump-maps" && i + 1 < argc) {
      maps_dir = argv[++i];
      std::filesystem::create_directories(maps_dir);
    } else if (a == "--profile" && i + 1 < argc) {
      profile_name = argv[++i];
    } else if (a == "--wav" && i + 1 < argc) {
      wav_path = argv[++i];
      keep_wav = true;
    } else if (a.rfind("--", 0) != 0) {
      games.push_back(a);
    } else {
      std::fprintf(stderr, "xfe-retro-host: unknown option %s\n", a.c_str());
      return 2;
    }
  }
  if (png_every) {
    std::filesystem::create_directories(png_dir);
  }

  const ProcessReport baseline = ReadProcess();
  PrintReport("before the core", baseline);
  if (!maps_dir.empty()) {
    DumpMaps(maps_dir / "maps-before.txt");
  }

  Core core;
  if (!OpenCore(core_path, core)) {
    return 1;
  }
  int status = 0;
  for (unsigned round = 1; round <= rounds && status == 0; ++round) {
    for (size_t g = 0; g < games.size() && status == 0; ++g) {
      const std::string& game = games[g];
      if (reload_lib && !core.lib && !OpenCore(core_path, core)) {
        return 1;
      }
      auto install = reinterpret_cast<ContentInstall>(
          LibrarySymbol(core.lib, "xfe_content_install"));
      std::vector<std::thread> install_threads;
      if (!installs.empty() && !install) {
        std::fprintf(stderr, "xfe-retro-host: no xfe_content_install\n");
        return 1;
      }
      // Past the last frame: before the game, with no game running.
      for (const auto& [at, package] : installs) {
        if (at >= frames && !InstallPackage(install, package)) {
          install_failed = true;
        }
      }
      if (!installs.empty()) {
        reinterpret_cast<ContentClose>(
            LibrarySymbol(core.lib, "xfe_content_close"))();
      }
      retro_game_info info{};
      info.path = game.c_str();
      if (!core.load_game(&info)) {
        std::fprintf(stderr, "xfe-retro-host: retro_load_game failed: %s\n",
                     game.c_str());
        status = 1;
        break;
      }
      // As Emutastic: the device after the load (context_reset in it).
      if (hw_vulkan::Requested()) {
        std::string error;
        if (!hw_vulkan::Create(validate, error)) {
          std::fprintf(stderr, "xfe-retro-host: Vulkan: %s\n", error.c_str());
          core.unload_game();
          hw_vulkan::Destroy();
          status = 1;
          break;
        }
      }
      retro_system_av_info av{};
      core.get_system_av_info(&av);
      std::printf("round %u, %s: %ux%u, %.3f fps, %.0f Hz\n", round,
                  game.c_str(), av.geometry.base_width, av.geometry.base_height,
                  av.timing.fps, av.timing.sample_rate);
      video_calls = dupe_frames = audio_frames = audio_nonzero = 0;
      hw_frames = 0;
      last_frame.clear();
      wav_samples.clear();
      const std::string stem = std::filesystem::path(game).stem().string();
      auto t0 = std::chrono::steady_clock::now();
      double slowest_ms = 0;
      // A stall: no retro_run for a while; realtime pacing carries on after
      // it instead of catching up.
      auto stall = [&](unsigned at) {
        for (const auto& [frame, ms] : stalls) {
          if (frame == at) {
            std::printf("frame %u: no retro_run for %u ms\n", at, ms);
            std::fflush(stdout);
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            t0 += std::chrono::milliseconds(ms);
          }
        }
      };
      // --pace-audio: the modeled device starts at its setpoint.
      device_queue = 48000.0 * 0.140;
      auto device_clock = std::chrono::steady_clock::now();
      auto run_start = device_clock;
      auto window_start = device_clock;
      uint64_t window_audio = 0;
      uint64_t window_new = 0;
      for (current_frame = 0; current_frame < frames; ++current_frame) {
        stall(current_frame);
        for (const auto& [at, package] : installs) {
          if (at == current_frame) {
            std::printf("frame %u: installing %s\n", at, package.c_str());
            install_threads.emplace_back([install, package] {
              if (!InstallPackage(install, package)) {
                install_failed = true;
              }
            });
          }
        }
        if (std::find(resets.begin(), resets.end(), current_frame) !=
            resets.end()) {
          std::printf("frame %u: retro_reset\n", current_frame);
          core.reset();
        }
        for (const auto& [at, kv] : option_changes) {
          const auto eq = kv.find('=');
          if (at != current_frame || eq == std::string::npos) {
            continue;
          }
          const std::string key = kv.substr(0, eq), value = kv.substr(eq + 1);
          auto it = std::find_if(options.begin(), options.end(),
                                 [&](const auto& o) { return o.first == key; });
          if (it != options.end()) {
            it->second = value;
          } else {
            options.emplace_back(key, value);
          }
          options_changed = true;
          std::printf("frame %u: option %s = %s\n", current_frame, key.c_str(),
                      value.c_str());
        }
        read_back_this_frame =
            png_every && (current_frame + 1) % png_every == 0;
        const auto c0 = std::chrono::steady_clock::now();
        core.run();
        slowest_ms =
            std::max(slowest_ms, std::chrono::duration<double, std::milli>(
                                     std::chrono::steady_clock::now() - c0)
                                     .count());
        if (png_every && (current_frame + 1) % png_every == 0) {
          char name[64];
          std::snprintf(name, sizeof(name), "-r%u-%06u.png", round,
                        current_frame + 1);
          if (SavePng(png_dir / (stem + name))) {
            std::printf("frame %u: %ux%u picture, mean brightness %.1f\n",
                        current_frame + 1, last_w, last_h, MeanBrightness());
          }
          last_frame.clear();
        }
        if (pace_audio && av.timing.fps > 0) {
          // Emutastic's setpoint is its queue's prefill level; the device
          // drains it at the sample rate.
          constexpr double kSetpointFrames = 48000.0 * 0.140;
          const auto period =
              std::chrono::duration<double>(1.0 / av.timing.fps);
          for (;;) {
            const auto now = std::chrono::steady_clock::now();
            const double drained =
                std::chrono::duration<double>(now - device_clock).count() *
                av.timing.sample_rate;
            device_clock = now;
            device_queue = std::max(0.0, device_queue - drained);
            if (device_queue <= kSetpointFrames && now - run_start >= period) {
              break;
            }
            // As Emutastic waits: sleep while more than 1.5 ms remain, then
            // spin.
            const double remaining_ms =
                std::max((device_queue - kSetpointFrames) * 1000.0 /
                             av.timing.sample_rate,
                         std::chrono::duration<double, std::milli>(
                             period - (now - run_start))
                             .count());
            if (remaining_ms > 1.5) {
              std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
          }
          run_start = std::chrono::steady_clock::now();
          if ((current_frame + 1) % 600 == 0) {
            const double secs =
                std::chrono::duration<double>(run_start - window_start).count();
            std::printf(
                "frames %u-%u: %.1f runs/s, %.1f new pictures/s, %.0f sound "
                "frames a run\n",
                current_frame - 598, current_frame + 1, 600.0 / secs,
                double(hw_frames - window_new) / secs,
                double(audio_frames - window_audio) / 600.0);
            window_start = run_start;
            window_audio = audio_frames;
            window_new = hw_frames;
          }
        } else if (realtime && av.timing.fps > 0) {
          std::this_thread::sleep_until(
              t0 + std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::duration<double>((current_frame + 1) /
                                                     av.timing.fps)));
        }
      }
      const double secs =
          std::chrono::duration<double>(std::chrono::steady_clock::now() - t0)
              .count();
      std::printf(
          "  %u frames in %.2f s (%.1f fps, slowest %.1f ms); %llu video "
          "calls (%llu Vulkan images, %llu repeated), last %ux%u; %llu audio "
          "frames, %llu non-zero samples\n",
          frames, secs, secs > 0 ? frames / secs : 0.0, slowest_ms,
          (unsigned long long)video_calls, (unsigned long long)hw_frames,
          (unsigned long long)dupe_frames, last_w, last_h,
          (unsigned long long)audio_frames, (unsigned long long)audio_nonzero);
      stall(frames);
      for (std::thread& thread : install_threads) {
        thread.join();
      }
      core.unload_game();
      // Emutastic's order: the game, then context_destroy and the device.
      hw_vulkan::Destroy();
      if (reload_lib) {
        CloseCore(core);
      }
      const ProcessReport after = ReadProcess();
      char what[64];
      std::snprintf(what, sizeof(what), "  after unload (round %u, game %zu)",
                    round, g + 1);
      PrintReport(what, after);
      if (!maps_dir.empty()) {
        char name[64];
        std::snprintf(name, sizeof(name), "maps-r%u-g%zu.txt", round, g + 1);
        DumpMaps(maps_dir / name);
      }
      // The core may keep its own threads alive while loaded; with the
      // library closed nothing of it may remain.
      if (check_teardown && reload_lib && after.threads > baseline.threads) {
        std::fprintf(stderr,
                     "xfe-retro-host: %ld threads left over after teardown\n",
                     after.threads - baseline.threads);
        status = 1;
      }
    }
  }
  if (keep_wav) {
    WriteWav(wav_path);
  }
  if (install_failed) {
    status = 1;
  }
  CloseCore(core);
  const ProcessReport end = ReadProcess();
  PrintReport("after the core", end);
  if (!maps_dir.empty()) {
    DumpMaps(maps_dir / "maps-end.txt");
  }
  if (validate) {
    std::printf("vulkan validation errors: %llu\n",
                (unsigned long long)hw_vulkan::ValidationErrors());
    if (hw_vulkan::ValidationErrors()) {
      status = 1;
    }
  }
  if (check_teardown && end.threads > baseline.threads) {
    std::fprintf(stderr,
                 "xfe-retro-host: %ld threads left over after retro_deinit\n",
                 end.threads - baseline.threads);
    status = 1;
  }
  return status;
}
