// Super Mario Galaxy 2 (SB4E01 / SB4P01 / SB4J01) Native Runner with:
// - Selectable Wii Remote + Nunchuk control presets (auto, gamepad-stick,
//   gamepad-gyro, kbm) for IR pointer, Shake-to-Spin, and Fluzzard/Ball Tilt
// - Local 2-Player Co-Star Luma ([Wiimote2])
// - Online Co-Star Luma Netplay (ENet UDP + --netplay-menu)
// - Recomp Achievements (Wii MEM1 + MEM2 RAM reader + 60 Hz frame poller;
//   safe no-op outside RecompLauncher)

#include "cache_affinity.hpp"
#include "dol_patch.hpp"
#include "frontend_config.hpp"
#include "moderngekko/game.hpp"
#include "moderngekko/runtime.hpp"
#include "netplay_session.hpp"
#include "smg2_controls.hpp"
#include "smg2_features.hpp"
#include "smg2_module_profile.hpp"
#include "smg2_prof.hpp"

#include <rl_achievements.h>

#include "Common/HookableEvent.h"
#include "Common/StringUtil.h"
#include "Core/Core.h"
#include "Core/HW/GPFifo.h"
#include "Core/HW/Memmap.h"
#include "Core/System.h"
#include "VideoCommon/BPMemory.h"
#include "VideoCommon/AsyncRequests.h"
#include "VideoCommon/EFBInterface.h"
#include "VideoCommon/Fifo.h"
#include "VideoCommon/FramebufferManager.h"
#include "VideoCommon/OpcodeDecoding.h"
#include "VideoCommon/PerformanceMetrics.h"
#include "VideoCommon/VideoCommon.h"
#include "VideoCommon/VideoEvents.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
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
#endif

namespace moderngekko::frontend {
int RunSmg2NetplayMenu(RuntimeConfig runtime_config,
                       ConfigResult frontend_config,
                       smg2::controls::Preset preset,
                       smg2::features::Smg2Settings smg2_settings,
                       int effective_volume);
int RunSmg2NetplayLobby(RuntimeConfig runtime_config,
                        ConfigResult frontend_config,
                        NetplayOptions options,
                        smg2::controls::Preset preset,
                        smg2::features::Smg2Settings smg2_settings,
                        int effective_volume);
}  // namespace moderngekko::frontend

namespace fs = std::filesystem;

namespace {
#ifndef MODERNGEKKO_RUNNER_NAME
#define MODERNGEKKO_RUNNER_NAME "SMG2RecompRunner"
#endif

#ifndef MODERNGEKKO_USER_DIRECTORY_NAME
#define MODERNGEKKO_USER_DIRECTORY_NAME "SMG2Recomp"
#endif

volatile std::sig_atomic_t s_stop_requested = 0;

void HandleStopSignal(int) { s_stop_requested = 1; }

// Recomp Achievements Wii memory callback: safely reads BOTH Wii MEM1
// (24 MB at 0x00000000 / 0x80000000) and MEM2 (64 MB at 0x10000000 / 0x90000000)
// while the core is running; returns 0 when stopped or out of bounds.
std::uint32_t ReadWiiRam(std::uint32_t address, std::uint8_t* buffer,
                         std::uint32_t num_bytes, void*) {
  if (!buffer || num_bytes == 0)
    return 0;
  auto& system = Core::System::GetInstance();
  if (Core::GetState(system) != Core::State::Running)
    return 0;
  auto& memory = system.GetMemory();
  const std::uint32_t phys = address & 0x1FFFFFFFu;

  // MEM1: 0x00000000 - 0x017FFFFF (24 MB)
  const std::uint8_t* ram = memory.GetRAM();
  const std::uint32_t ram_size = memory.GetRamSize();
  if (ram && phys < ram_size && num_bytes <= ram_size - phys) {
    std::memcpy(buffer, ram + phys, num_bytes);
    return num_bytes;
  }

  // MEM2: 0x10000000 - 0x13FFFFFF (64 MB)
  constexpr std::uint32_t kMem2Base = 0x10000000u;
  const std::uint8_t* exram = memory.GetEXRAM();
  const std::uint32_t exram_size = memory.GetExRamSize();
  if (exram && phys >= kMem2Base) {
    const std::uint32_t off = phys - kMem2Base;
    if (off < exram_size && num_bytes <= exram_size - off) {
      std::memcpy(buffer, exram + off, num_bytes);
      return num_bytes;
    }
  }
  return 0;
}

struct GxLiveConfig {
  std::uint32_t struct_size;
  const char* window_title;
  std::uint32_t window_width;
  std::uint32_t window_height;
  int vsync;
  std::uint8_t* mem1;
  std::uint32_t mem1_size;
  std::uint8_t* mem2;
  std::uint32_t mem2_size;
};

class GxLiveHost;

// EFB peeks answered by gxlive when Dolphin's renderer is Null (its own
// NullEFBInterface returns 0). gxlive returns the raw colour (a<<24 | r<<16 |
// g<<8 | b) and Z24; the pixel format conversions below are
// HardwareEFBInterface's. Pokes are not supported.
class GxLiveEFBInterface final : public EFBInterfaceBase {
public:
  explicit GxLiveEFBInterface(GxLiveHost* host) : host_(host) {}
  // SMG2_PEEK_COMPARE=<file>: Dolphin's renderer is on as well; every peek asks
  // both, logs "kind x y dolphin gxlive" and returns Dolphin's value.
  GxLiveEFBInterface(GxLiveHost* host, std::unique_ptr<EFBInterfaceBase> inner,
                     std::FILE* log)
      : host_(host), inner_(std::move(inner)), log_(log) {}

  void ReinterpretPixelData(EFBReinterpretType) override {}
  void PokeColor(u16 x, u16 y, u32 color) override;
  void PokeDepth(u16 x, u16 y, u32 depth) override;

protected:
  u32 PeekColorInternal(u16 x, u16 y) override;
  u32 PeekDepthInternal(u16 x, u16 y) override;

private:
  void NotePoke(const char* kind, u16 x, u16 y, u32 value);
  // SMG2_PEEK_COMPARE_PROBE=1: after each game peek also compare a few fixed
  // pixels (logged as "P x y dolphin gxlive ok") to find rasterisation
  // differences at the screen edges.
  void ProbeDepth();
  // SMG2_PEEK_COMPARE_SYNC=1: let Dolphin's GPU thread consume the whole FIFO
  // before it answers, so the reference has seen everything the game wrote
  // (without it the answer depends on how far the GPU thread has got).
  void DrainDolphinGpu() const {
    if (!drain_gpu_)
      return;
    Core::System::GetInstance().GetFifo().FlushGpu();
    if (std::getenv("SMG2_PEEK_COMPARE_INVALIDATE"))
      AsyncRequests::GetInstance()->PushBlockingEvent(
          [] { g_framebuffer_manager->InvalidatePeekCache(true); });
  }

  GxLiveHost* host_;
  bool drain_gpu_ = std::getenv("SMG2_PEEK_COMPARE_SYNC") != nullptr;
  bool probe_ = std::getenv("SMG2_PEEK_COMPARE_PROBE") != nullptr;
  std::unique_ptr<EFBInterfaceBase> inner_;
  std::FILE* log_ = nullptr;
  unsigned long long compared_ = 0;
  unsigned pokes_logged_ = 0;
};

class GxLiveHost final {
public:
  GxLiveHost() = default;
  ~GxLiveHost() { Unload(); }

  GxLiveHost(const GxLiveHost&) = delete;
  GxLiveHost& operator=(const GxLiveHost&) = delete;

  bool Load(const fs::path& dll_path) {
    Unload();
    std::error_code ec;
    const fs::path abs_path = fs::absolute(dll_path, ec);
    const fs::path& load_path = ec ? dll_path : abs_path;
#if defined(_WIN32)
    library_ = LoadLibraryExW(
        load_path.c_str(), nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!library_) {
      library_ = LoadLibraryExW(load_path.c_str(), nullptr,
                                LOAD_WITH_ALTERED_SEARCH_PATH);
    }
    if (!library_) {
      std::cerr << "gxcore: failed to load " << PathToString(load_path)
                << " (error " << GetLastError() << ")\n";
      return false;
    }
#else
    library_ = dlopen(load_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!library_) {
      const char* err = dlerror();
      std::cerr << "gxcore: failed to load " << PathToString(load_path) << ": "
                << (err ? err : "unknown error") << '\n';
      return false;
    }
#endif
    if (!ResolveSymbol("gxlive_init", init_) ||
        !ResolveSymbol("gxlive_write_fifo", write_fifo_) ||
        !ResolveSymbol("gxlive_pump", pump_) ||
        !ResolveSymbol("gxlive_frames_presented", frames_presented_) ||
        !ResolveSymbol("gxlive_should_quit", should_quit_) ||
        !ResolveSymbol("gxlive_last_error", last_error_) ||
        !ResolveSymbol("gxlive_shutdown", shutdown_)) {
      Unload();
      return false;
    }
    // Optional: older gxlive.dll builds have no EFB peeks.
    peek_color_ = ResolveOptional<PeekFn>("gxlive_peek_color");
    peek_depth_ = ResolveOptional<PeekFn>("gxlive_peek_depth");
    return true;
  }

  // True while gxlive answers EFB peeks (gxlive running, peek symbols found,
  // Dolphin's renderer is Null).
  bool PeeksRouted() const { return peeks_routed_; }
  std::uint64_t FramesPresented() const {
    return initialized_ && frames_presented_ ? frames_presented_() : 0;
  }
  bool PeekColor(u32 x, u32 y, u32* out) const {
    return peeks_routed_ && peek_color_ && peek_color_(x, y, out) != 0;
  }
  bool PeekDepth(u32 x, u32 y, u32* out) const {
    return peeks_routed_ && peek_depth_ && peek_depth_(x, y, out) != 0;
  }

  void Attach(moderngekko::Runtime* runtime, std::string window_title,
              bool vsync) {
    runtime_ = runtime;
    window_title_ = std::move(window_title);
    vsync_ = vsync;
    state_hook_ = Core::AddOnStateChangedCallback(
        [this](Core::State state) { OnStateChanged(state); });
  }

  void Detach() {
    state_hook_ = {};
    vi_hook_ = {};
    Core::System::GetInstance().GetGPFifo().SetFifoTap(nullptr, nullptr);
    runtime_ = nullptr;
  }

private:
  using InitFn = int (*)(const GxLiveConfig*);
  using WriteFifoFn = void (*)(const std::uint8_t*, std::uint32_t);
  using PumpFn = void (*)();
  using FramesPresentedFn = std::uint64_t (*)();
  using ShouldQuitFn = int (*)();
  using LastErrorFn = const char* (*)();
  using ShutdownFn = void (*)();
  using PeekFn = int (*)(std::uint32_t, std::uint32_t, std::uint32_t*);

  template <typename Fn>
  Fn ResolveOptional(const char* name) {
#if defined(_WIN32)
    return reinterpret_cast<Fn>(GetProcAddress(library_, name));
#else
    return reinterpret_cast<Fn>(dlsym(library_, name));
#endif
  }

  static bool IsNullBackend(const std::string& name) {
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lower == "null";
  }

  template <typename Fn>
  bool ResolveSymbol(const char* name, Fn& out) {
#if defined(_WIN32)
    FARPROC proc = GetProcAddress(library_, name);
#else
    void* proc = dlsym(library_, name);
#endif
    if (!proc) {
      std::cerr << "gxcore: missing required export '" << name << "'\n";
      return false;
    }
    out = reinterpret_cast<Fn>(proc);
    return true;
  }

  static void FifoTap(const u8* bytes, u32 size, void* user) {
    auto* host = static_cast<GxLiveHost*>(user);
    host->write_fifo_(bytes, size);
  }

  void ReportLastErrorOnce() {
    if (error_reported_ || !last_error_)
      return;
    const char* err = last_error_();
    if (err && *err) {
      error_reported_ = true;
      std::fprintf(stderr, "gxcore: %s\n", err);
      std::fflush(stderr);
    }
  }

  void OnStateChanged(Core::State state) {
    if ((state == Core::State::Running || state == Core::State::Paused) &&
        Core::IsCPUThread() && !initialized_ && !init_failed_) {
      auto& system = Core::System::GetInstance();
      auto& memory = system.GetMemory();
      if (!memory.IsInitialized() || !memory.GetRAM())
        return;

      GxLiveConfig cfg{};
      cfg.struct_size = static_cast<std::uint32_t>(sizeof(GxLiveConfig));
      cfg.window_title = window_title_.c_str();
      cfg.window_width = 0;
      cfg.window_height = 0;
      cfg.vsync = vsync_ ? 1 : 0;
      cfg.mem1 = memory.GetRAM();
      cfg.mem1_size = memory.GetRamSizeReal();
      cfg.mem2 = memory.GetEXRAM();
      cfg.mem2_size = cfg.mem2 ? memory.GetExRamSizeReal() : 0u;

      const int ok = init_(&cfg);
      ReportLastErrorOnce();
      if (!ok) {
        std::fprintf(stderr, "gxcore: gxlive_init failed\n");
        std::fflush(stderr);
        init_failed_ = true;
        return;
      }

      initialized_ = true;
      if (peek_color_ && peek_depth_ && runtime_ && !std::getenv("SMG2_NO_GXLIVE_PEEK") &&
          g_efb_interface) {
        const char* compare = std::getenv("SMG2_PEEK_COMPARE");
        if (IsNullBackend(runtime_->GetConfig().graphics.backend)) {
          g_efb_interface = std::make_unique<GxLiveEFBInterface>(this);
          peeks_routed_ = true;
          std::fprintf(stderr, "gxcore: EFB peeks are answered by gxlive\n");
          std::fflush(stderr);
        } else if (compare && *compare) {
          std::FILE* log = std::fopen(compare, "w");
          g_efb_interface = std::make_unique<GxLiveEFBInterface>(
              this, std::move(g_efb_interface), log);
          peeks_routed_ = true;
          std::fprintf(stderr, "gxcore: EFB peeks: comparing Dolphin and gxlive (%s)\n", compare);
          std::fflush(stderr);
        }
      }
      // gxcore renders and Dolphin's renderer is Null: Dolphin's video thread
      // only needs to keep CP/PE behaviour (FIFO pointers, breakpoints, draw
      // done, tokens), so it skips vertex loading, XF, textures and EFB/XFB
      // copies. SMG2_GXCORE_FULL_NULL=1 keeps the full Null path (A/B).
      if (runtime_ && IsNullBackend(runtime_->GetConfig().graphics.backend) &&
          !std::getenv("SMG2_GXCORE_FULL_NULL")) {
        OpcodeDecoder::g_scan_only.store(true, std::memory_order_relaxed);
        scan_only_ = true;
        std::fprintf(stderr, "gxcore: Dolphin video runs scan-only (Null backend)\n");
        std::fflush(stderr);
      }
      last_stats_time_ = std::chrono::steady_clock::now();
      last_gx_frames_ = frames_presented_();
      system.GetGPFifo().SetFifoTap(&GxLiveHost::FifoTap, this);
      vi_hook_ = system.GetVideoEvents().vi_end_field_event.Register(
          [this] { OnViField(); });
    } else if (state == Core::State::Uninitialized && Core::IsCPUThread() &&
               initialized_) {
      auto& system = Core::System::GetInstance();
      system.GetGPFifo().SetFifoTap(nullptr, nullptr);
      vi_hook_ = {};
      peeks_routed_ = false;
      if (scan_only_) {
        OpcodeDecoder::g_scan_only.store(false, std::memory_order_relaxed);
        scan_only_ = false;
      }
      ReportLastErrorOnce();
      shutdown_();
      initialized_ = false;
    }
  }

  void OnViField() {
    pump_();
    ReportLastErrorOnce();
    if (!quit_requested_ && should_quit_()) {
      quit_requested_ = true;
      if (runtime_)
        runtime_->RequestStop();
    }

    const auto now = std::chrono::steady_clock::now();
    const double elapsed =
        std::chrono::duration<double>(now - last_stats_time_).count();
    if (elapsed >= 5.0) {
      const std::uint64_t frames = frames_presented_();
      const std::uint64_t delta = frames - last_gx_frames_;
      const double gx_fps = static_cast<double>(delta) / elapsed;
      const double dolphin_fps =
          Core::System::GetInstance().GetPerfMetrics().GetFPS();
      std::fprintf(stderr,
                   "[gxcore] fps=%.1f (frames=%llu, +%llu in %.2fs) | "
                   "dolphin_fps=%.1f\n",
                   gx_fps, static_cast<unsigned long long>(frames),
                   static_cast<unsigned long long>(delta), elapsed,
                   dolphin_fps);
      std::fflush(stderr);
      last_stats_time_ = now;
      last_gx_frames_ = frames;
    }
  }

  void Unload() {
    Detach();
    init_ = nullptr;
    write_fifo_ = nullptr;
    pump_ = nullptr;
    frames_presented_ = nullptr;
    should_quit_ = nullptr;
    last_error_ = nullptr;
    shutdown_ = nullptr;
    peek_color_ = nullptr;
    peek_depth_ = nullptr;
    peeks_routed_ = false;
    if (library_) {
#if defined(_WIN32)
      FreeLibrary(library_);
#else
      dlclose(library_);
#endif
      library_ = nullptr;
    }
  }

#if defined(_WIN32)
  HMODULE library_ = nullptr;
#else
  void* library_ = nullptr;
#endif
  InitFn init_ = nullptr;
  WriteFifoFn write_fifo_ = nullptr;
  PumpFn pump_ = nullptr;
  FramesPresentedFn frames_presented_ = nullptr;
  ShouldQuitFn should_quit_ = nullptr;
  LastErrorFn last_error_ = nullptr;
  ShutdownFn shutdown_ = nullptr;
  PeekFn peek_color_ = nullptr;
  PeekFn peek_depth_ = nullptr;
  bool peeks_routed_ = false;
  bool scan_only_ = false;

  moderngekko::Runtime* runtime_ = nullptr;
  std::string window_title_;
  bool vsync_ = false;
  bool initialized_ = false;
  bool init_failed_ = false;
  bool error_reported_ = false;
  bool quit_requested_ = false;
  std::chrono::steady_clock::time_point last_stats_time_{};
  std::uint64_t last_gx_frames_ = 0;
  Common::EventHook state_hook_;
  Common::EventHook vi_hook_;
};

u32 GxLiveEFBInterface::PeekColorInternal(u16 x, u16 y) {
  u32 color = 0;
  const bool ok = host_->PeekColor(x, y, &color);
  if (inner_) {
    DrainDolphinGpu();
    const u32 reference = inner_->PeekColor(x, y);
    if (log_ && compared_++ < 400000)
      std::fprintf(log_, "C %u %u %08x %08x %d\n", x, y, reference, ok ? color : 0u, ok ? 1 : 0);
    return reference;
  }
  if (!ok)
    return 0;
  if (bpmem.zcontrol.pixel_format == PixelFormat::RGBA6_Z24)
    color = RGBA8ToRGBA6ToRGBA8(color);
  else if (bpmem.zcontrol.pixel_format == PixelFormat::RGB565_Z16)
    color = RGBA8ToRGB565ToRGBA8(color);
  if (bpmem.zcontrol.pixel_format != PixelFormat::RGBA6_Z24)
    color |= 0xFF000000;
  return color;
}

u32 GxLiveEFBInterface::PeekDepthInternal(u16 x, u16 y) {
  u32 z24 = 0;
  const bool ok = host_->PeekDepth(x, y, &z24);
  if (inner_) {
    DrainDolphinGpu();
    const u32 reference = inner_->PeekDepth(x, y);
    if (probe_ && log_)
      ProbeDepth();
    if (log_ && compared_++ < 400000) {
      // gx column: the value gxlive would return (Z16 compressed in RGB565_Z16 mode).
      const u32 gx = !ok ? 0u
                         : (bpmem.zcontrol.pixel_format == PixelFormat::RGB565_Z16
                                ? CompressZ16(z24, bpmem.zcontrol.zformat)
                                : z24);
      std::fprintf(log_, "Z %u %u %08x %08x %d\n", x, y, reference, gx, ok ? 1 : 0);
      std::fflush(log_);
    }
    return reference;
  }
  if (!ok)
    return 0;
  // RGB565_Z16 peeks return the 16 bit compressed value (as Dolphin does).
  if (bpmem.zcontrol.pixel_format == PixelFormat::RGB565_Z16)
    return CompressZ16(z24, bpmem.zcontrol.zformat);
  return z24;
}

void GxLiveEFBInterface::ProbeDepth() {
  static const u16 pts[][2] = {{0, 0},   {1, 0},     {0, 1},     {1, 1},     {2, 2},
                                {8, 8},  {320, 228}, {639, 0},   {0, 455},   {639, 455},
                                {638, 454}, {320, 0}, {0, 228},  {639, 228}, {320, 455}};
  for (const auto& pt : pts) {
    u32 z24 = 0;
    const bool ok = host_->PeekDepth(pt[0], pt[1], &z24);
    const u32 reference = inner_->PeekDepth(pt[0], pt[1]);
    const u32 gx = !ok ? 0u
                       : (bpmem.zcontrol.pixel_format == PixelFormat::RGB565_Z16
                              ? CompressZ16(z24, bpmem.zcontrol.zformat)
                              : z24);
    std::fprintf(log_, "P %u %u %08x %08x %d\n", pt[0], pt[1], reference, gx, ok ? 1 : 0);
  }
}

void GxLiveEFBInterface::PokeColor(u16 x, u16 y, u32 color) {
  NotePoke("color", x, y, color);
}

void GxLiveEFBInterface::PokeDepth(u16 x, u16 y, u32 depth) {
  NotePoke("depth", x, y, depth);
}

void GxLiveEFBInterface::NotePoke(const char* kind, u16 x, u16 y, u32 value) {
  if (pokes_logged_ >= 8)
    return;
  ++pokes_logged_;
  std::fprintf(stderr, "gxcore: EFB %s poke (%u,%u)=%08x ignored (not supported)\n", kind, x,
               y, value);
}

void Usage() {
  std::cerr << "usage: " MODERNGEKKO_RUNNER_NAME
               " [--game <extracted-root>] [--module <path>]\n"
               "       [--user-dir <path>] [--title <text>] [--load-state <path>]\n"
               "       [--graphics <backend>] [--audio <backend>] [--mute] [--volume <0-100>]\n"
               "       [--aspect <auto|16:9|4:3|21:9|32:9|stretch>] [--vsync | --no-vsync]\n"
               "       [--anisotropy <1|2|4|8|16>] [--msaa <1|2|4|8>] [--show-fps | --no-show-fps]\n"
               "       [--autosave <minutes>] [--autosave-seconds <seconds>]\n"
               "       [--autosave-slots <1-10>] [--resume-autosave] [--no-autosave]\n"
               "       [--controls <auto|gamepad-stick|gamepad-gyro|kbm>]\n"
               "       [--co-star | --single-player] [--auto-controllers]\n"
               "       [--mods <directory>] [--no-mods]\n"
               "       [--wayland] [-X11] [--headless] [--require-module] [--fifo-playback <log.dff>]\n"
               "       [--gxcore <path>]\n"
               "       [--cache-affinity | --no-cache-affinity]\n"
               "       [--netplay-menu | --netplay-host | --netplay-join <host>] [--netplay-port <port>]\n"
               "       [--nickname <name>] [--buffer <auto|1-20>] [--controller <device>]...\n"
               "       With no --game, boots the path in default-game.txt.\n";
}

fs::path ReadDefaultGame(const fs::path& user_directory,
                         const fs::path& executable_directory) {
#ifdef MODERNGEKKO_PORTABLE_DEFAULT_GAME
  const fs::path default_file = executable_directory / "default-game.txt";
#else
  const fs::path default_file = user_directory / "default-game.txt";
#endif
  std::ifstream file(default_file);
  std::string path;
  std::getline(file, path);
  if (!path.empty() && path.back() == '\r')
    path.pop_back();
  fs::path result(path);
  if (result.is_relative())
    result = executable_directory / result;
  return result;
}

fs::path DefaultUserDirectory() {
#if defined(_WIN32)
  if (const char* local_app_data = std::getenv("LOCALAPPDATA"))
    return fs::path(local_app_data) / MODERNGEKKO_USER_DIRECTORY_NAME;
#endif
  if (const char* xdg = std::getenv("XDG_DATA_HOME"))
    return fs::path(xdg) / MODERNGEKKO_USER_DIRECTORY_NAME;
  if (const char* home = std::getenv("HOME"))
    return fs::path(home) / ".local" / "share" / MODERNGEKKO_USER_DIRECTORY_NAME;
  return std::string(MODERNGEKKO_USER_DIRECTORY_NAME) + "-user";
}

std::string LibrarySuffix() {
#if defined(_WIN32)
  return ".dll";
#elif defined(__APPLE__)
  return ".dylib";
#else
  return ".so";
#endif
}

fs::path ExecutableDirectory(const char* argv0) {
  std::error_code ec;
#if defined(_WIN32)
  wchar_t buf[MAX_PATH * 4]{};
  const DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
  if (len > 0 && len < std::size(buf))
    return fs::path(buf).parent_path();
#elif defined(__linux__)
  const fs::path proc_exe = fs::read_symlink("/proc/self/exe", ec);
  if (!ec)
    return proc_exe.parent_path();
  ec.clear();
#endif
  const fs::path exe = fs::weakly_canonical(argv0, ec);
  return ec ? fs::current_path() : exe.parent_path();
}

bool ModuleStampMatches(const fs::path& stamp_file) {
  std::ifstream in(stamp_file);
  std::string line;
  if (!in || !std::getline(in, line))
    return false;
  while (!line.empty() && (line.back() == '\r' || line.back() == ' ' ||
                           line.back() == '\t'))
    line.pop_back();
  return line == smg2::kNativeModuleBuildProfile;
}

bool RunSiblingPrepare(const fs::path& exe_dir, const fs::path& user_dir,
                       const fs::path& game_root) {
#if defined(_WIN32)
  const fs::path prepare_exe = exe_dir / "SMG2RecompPrepare.exe";
#else
  const fs::path prepare_exe = exe_dir / "SMG2RecompPrepare";
#endif
  std::error_code ec;
  if (!fs::is_regular_file(prepare_exe, ec))
    return false;
#if defined(_WIN32)
  std::wstring cmd =
      L"\"" + prepare_exe.wstring() + L"\" --data \"" + user_dir.wstring() +
      L"\" --game=\"" + game_root.wstring() + L"\"";
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  DWORD exit_code = 1;
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr,
                      exe_dir.wstring().c_str(), &si, &pi)) {
    return false;
  }
  WaitForSingleObject(pi.hProcess, INFINITE);
  GetExitCodeProcess(pi.hProcess, &exit_code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return exit_code == 0;
#else
  const std::string cmd = "\"" + prepare_exe.string() + "\" --data \"" +
                          user_dir.string() + "\" --game=\"" +
                          game_root.string() + "\"";
  return std::system(cmd.c_str()) == 0;
#endif
}

// Configure WiimoteNew.ini ONLY if missing, forced (--auto-controllers), or if
// the user explicitly selected a preset / co-star toggle that differs from the
// existing SMG2 profile. Avoids unnecessary SDL_Init/SDL_Quit calls before
// Vulkan startup (which can trigger 0xC000041D on Windows teardown).
void EnsureSmg2Wiimotes(const fs::path& user_directory,
                        std::optional<smg2::controls::Preset> explicit_preset,
                        std::optional<bool> explicit_costar,
                        bool force_refresh) {
  const smg2::controls::Preset requested =
      explicit_preset.value_or(smg2::controls::Preset::Auto);
  const bool enable_costar = explicit_costar.value_or(true);

  if (!force_refresh &&
      smg2::controls::HasCurrentSmg2Profile(user_directory, explicit_preset,
                                            explicit_costar)) {
    return;
  }

  std::vector<smg2::controls::DetectedGamepad> pads;
  if (requested != smg2::controls::Preset::KeyboardMouse)
    pads = smg2::controls::ProbeConnectedGamepads();

  const auto written = smg2::controls::WriteWiimoteConfig(
      user_directory, requested, pads, enable_costar);
  if (written.ok) {
    std::cout << "controls: preset="
              << smg2::controls::PresetName(written.effective_preset)
              << " P1=" << written.p1_device;
    if (!written.p2_device.empty())
      std::cout << " P2(Co-Star)=" << written.p2_device;
    std::cout << '\n';
  }
}

// Ensure Dolphin.ini has Dual Core (CPUThread = True) enabled if not already
// configured, since Dolphin's Windows default is single-core and SMG2 needs
// separate CPU/GPU threads to hold 60 FPS during gameplay.
void EnsureSmg2PerformanceIni(const fs::path& user_directory) {
  std::error_code ec;
  const fs::path config_dir = user_directory / "Config";
  fs::create_directories(config_dir, ec);
  const fs::path dolphin_ini = config_dir / "Dolphin.ini";
  std::string content;
  if (fs::is_regular_file(dolphin_ini, ec)) {
    std::ifstream in(dolphin_ini);
    content.assign(std::istreambuf_iterator<char>(in),
                   std::istreambuf_iterator<char>());
  }
  if (content.find("CPUThread") == std::string::npos) {
    const auto core_pos = content.find("[Core]");
    if (core_pos != std::string::npos) {
      const auto line_end = content.find('\n', core_pos);
      const std::size_t insert_at =
          (line_end == std::string::npos) ? content.size() : line_end + 1;
      const std::string prefix =
          (line_end == std::string::npos && !content.empty()) ? "\n" : "";
      content.insert(insert_at, prefix + "CPUThread = True\n");
    } else {
      if (!content.empty() && content.back() != '\n')
        content.push_back('\n');
      content += "[Core]\nCPUThread = True\nFastDiscSpeed = False\n";
    }
    std::ofstream out(dolphin_ini, std::ios::trunc);
    if (out)
      out << content;
  }
}

int RunMain(int argc, char** argv) {
#if defined(_WIN32)
  if (!std::getenv("SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD"))
    _putenv_s("SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD", "1");
#else
  setenv("SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD", "1", 0);
#endif
  moderngekko::RuntimeConfig config;
  config.user_directory = DefaultUserDirectory();
  const fs::path executable_directory = ExecutableDirectory(argv[0]);
#ifdef MODERNGEKKO_DEFAULT_WINDOW_TITLE
  config.window_title = MODERNGEKKO_DEFAULT_WINDOW_TITLE;
#endif
  fs::path module_path;
  fs::path gxcore_path;
  bool use_default_mods = true;
  bool auto_controllers = false;
  bool require_module = false;
  std::optional<smg2::controls::Preset> requested_preset;
  std::optional<bool> requested_costar;
  std::optional<int> requested_volume;
  std::optional<std::string> requested_aspect;
  std::optional<bool> requested_vsync;
  std::optional<int> requested_anisotropy;
  std::optional<int> requested_msaa;
  std::optional<bool> requested_show_fps;
  std::optional<int> requested_autosave_minutes;
  std::optional<int> requested_autosave_seconds;
  std::optional<int> requested_autosave_slots;
  bool resume_autosave_flag = false;
  bool no_autosave_flag = false;
  bool netplay_menu = false;
  std::optional<moderngekko::frontend::NetplayRole> netplay_role;
  std::string netplay_address;
  std::optional<std::uint16_t> netplay_port;
  std::string netplay_nickname;
  std::string netplay_buffer;
  std::vector<std::string> netplay_controllers;

  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    const auto value = [&](const char* option) -> const char* {
      if (i + 1 >= argc) {
        std::cerr << option << " requires a value\n";
        std::exit(2);
      }
      return argv[++i];
    };
    if (arg == "--game")
      config.game_root = value("--game");
    else if (arg == "--module")
      module_path = value("--module");
    else if (arg == "--user-dir")
      config.user_directory = value("--user-dir");
    else if (arg == "--title")
      config.window_title = value("--title");
    else if (arg == "--load-state") {
      fs::path state = StringToPath(value("--load-state"));
      if (!fs::is_regular_file(state)) {
        std::cerr << "savestate not found: " << PathToString(state) << '\n';
        return 2;
      }
      config.load_state_path = std::move(state);
    } else if (arg == "--graphics")
      config.graphics.backend = value("--graphics");
    else if (arg == "--audio")
      config.audio.backend = value("--audio");
    else if (arg == "--controls") {
      const char* v = value("--controls");
      const auto parsed = smg2::controls::ParsePreset(v);
      if (!parsed) {
        std::cerr << "invalid --controls preset '" << v
                  << "' (use auto, gamepad-stick, gamepad-gyro, or kbm)\n";
        return 2;
      }
      requested_preset = *parsed;
    } else if (arg == "--co-star")
      requested_costar = true;
    else if (arg == "--single-player")
      requested_costar = false;
    else if (arg == "--mods")
      config.mod_directories.emplace_back(value("--mods"));
    else if (arg == "--no-mods")
      use_default_mods = false;
    else if (arg == "-X11" || arg == "--x11")
      config.window_system = moderngekko::WindowSystem::X11;
    else if (arg == "--wayland")
      config.window_system = moderngekko::WindowSystem::Wayland;
    else if (arg == "--mute")
      config.audio.mute = true;
    else if (arg == "--volume") {
      const std::string vol_value = value("--volume");
      int vol = -1;
      const auto parsed = std::from_chars(
          vol_value.data(), vol_value.data() + vol_value.size(), vol);
      if (parsed.ec != std::errc{} ||
          parsed.ptr != vol_value.data() + vol_value.size() ||
          vol < smg2::features::kMinVolume ||
          vol > smg2::features::kMaxVolume) {
        std::cerr << "--volume must be an integer between "
                  << smg2::features::kMinVolume << " and "
                  << smg2::features::kMaxVolume << '\n';
        return 2;
      }
      requested_volume = vol;
    } else if (arg == "--aspect") {
      const char* v = value("--aspect");
      const auto parsed = smg2::features::ParseAspectRatio(v);
      if (!parsed) {
        std::cerr << "invalid --aspect '" << v
                  << "' (use auto, 16:9, 4:3, 21:9, 32:9, or stretch)\n";
        return 2;
      }
      requested_aspect = *parsed;
    } else if (arg == "--vsync")
      requested_vsync = true;
    else if (arg == "--no-vsync")
      requested_vsync = false;
    else if (arg == "--anisotropy") {
      const std::string af_value = value("--anisotropy");
      int af = -1;
      const auto parsed =
          std::from_chars(af_value.data(), af_value.data() + af_value.size(), af);
      if (parsed.ec != std::errc{} ||
          parsed.ptr != af_value.data() + af_value.size() ||
          !smg2::features::IsValidAnisotropy(af)) {
        std::cerr << "--anisotropy must be one of 1, 2, 4, 8, or 16\n";
        return 2;
      }
      requested_anisotropy = af;
    } else if (arg == "--msaa") {
      const std::string msaa_value = value("--msaa");
      int msaa = -1;
      const auto parsed = std::from_chars(
          msaa_value.data(), msaa_value.data() + msaa_value.size(), msaa);
      if (parsed.ec != std::errc{} ||
          parsed.ptr != msaa_value.data() + msaa_value.size() ||
          !smg2::features::IsValidMsaa(msaa)) {
        std::cerr << "--msaa must be one of 1, 2, 4, or 8\n";
        return 2;
      }
      requested_msaa = msaa;
    } else if (arg == "--show-fps")
      requested_show_fps = true;
    else if (arg == "--no-show-fps")
      requested_show_fps = false;
    else if (arg == "--autosave") {
      const std::string min_value = value("--autosave");
      int mins = -1;
      const auto parsed = std::from_chars(
          min_value.data(), min_value.data() + min_value.size(), mins);
      if (parsed.ec != std::errc{} ||
          parsed.ptr != min_value.data() + min_value.size() ||
          mins < smg2::features::kMinAutosaveIntervalMinutes ||
          mins > smg2::features::kMaxAutosaveIntervalMinutes) {
        std::cerr << "--autosave must be an integer between "
                  << smg2::features::kMinAutosaveIntervalMinutes << " and "
                  << smg2::features::kMaxAutosaveIntervalMinutes << '\n';
        return 2;
      }
      requested_autosave_minutes = mins;
    } else if (arg == "--autosave-seconds") {
      const std::string sec_value = value("--autosave-seconds");
      int secs = -1;
      const auto parsed = std::from_chars(
          sec_value.data(), sec_value.data() + sec_value.size(), secs);
      if (parsed.ec != std::errc{} ||
          parsed.ptr != sec_value.data() + sec_value.size() || secs < 0 ||
          secs > 3600) {
        std::cerr << "--autosave-seconds must be an integer between 0 and 3600\n";
        return 2;
      }
      requested_autosave_seconds = secs;
    } else if (arg == "--autosave-slots") {
      const std::string slots_value = value("--autosave-slots");
      int slots = -1;
      const auto parsed = std::from_chars(
          slots_value.data(), slots_value.data() + slots_value.size(), slots);
      if (parsed.ec != std::errc{} ||
          parsed.ptr != slots_value.data() + slots_value.size() ||
          slots < smg2::features::kMinAutosaveSlots ||
          slots > smg2::features::kMaxAutosaveSlots) {
        std::cerr << "--autosave-slots must be an integer between "
                  << smg2::features::kMinAutosaveSlots << " and "
                  << smg2::features::kMaxAutosaveSlots << '\n';
        return 2;
      }
      requested_autosave_slots = slots;
    } else if (arg == "--resume-autosave")
      resume_autosave_flag = true;
    else if (arg == "--no-autosave")
      no_autosave_flag = true;
    else if (arg == "--automation-dir")
      config.automation.directory = value("--automation-dir");
    else if (arg == "--fifo-playback") {
      // Renderer reference: play a .dff in Dolphin and dump each frame.
      config.fifo_playback_path = StringToPath(value("--fifo-playback"));
      no_autosave_flag = true;
    } else if (arg == "--gxcore")
      gxcore_path = StringToPath(value("--gxcore"));
    else if (arg == "--headless")
      config.headless = true;
    else if (arg == "--allow-interpreter") {
      std::cerr << "SMG2Recomp requires a native static-recompilation module; "
                   "--allow-interpreter (running without a module) is not supported.\n";
      return 2;
    } else if (arg == "--require-module")
      require_module = true;
    else if (arg == "--auto-controllers")
      auto_controllers = true;
    else if (arg == "--cache-affinity" || arg == "--no-cache-affinity")
      ;
    else if (arg == "--netplay-menu")
      netplay_menu = true;
    else if (arg == "--netplay-host")
      netplay_role = moderngekko::frontend::NetplayRole::Host;
    else if (arg == "--netplay-join") {
      netplay_role = moderngekko::frontend::NetplayRole::Join;
      netplay_address = value("--netplay-join");
    } else if (arg == "--netplay-port") {
      const std::string port_value = value("--netplay-port");
      unsigned int port = 0;
      const auto parsed = std::from_chars(
          port_value.data(), port_value.data() + port_value.size(), port);
      if (parsed.ec != std::errc{} ||
          parsed.ptr != port_value.data() + port_value.size() || port == 0 ||
          port > 65535) {
        std::cerr << "--netplay-port must be between 1 and 65535\n";
        return 2;
      }
      netplay_port = static_cast<std::uint16_t>(port);
    } else if (arg == "--nickname")
      netplay_nickname = value("--nickname");
    else if (arg == "--buffer")
      netplay_buffer = value("--buffer");
    else if (arg == "--controller")
      netplay_controllers.emplace_back(value("--controller"));
    else if (arg == "--help" || arg == "-h") {
      Usage();
      return 0;
    } else {
      std::cerr << "unknown option: " << arg << '\n';
      Usage();
      return 2;
    }
  }

  if (config.game_root.empty())
    config.game_root =
        ReadDefaultGame(config.user_directory, executable_directory);
  if (config.game_root.empty()) {
    std::cerr << "no game configured; use --game once or create "
              << (config.user_directory / "default-game.txt") << '\n';
    Usage();
    return 2;
  }

  std::error_code ec;
  fs::create_directories(config.user_directory / "Cache" / "Shaders", ec);
  EnsureSmg2PerformanceIni(config.user_directory);

  const smg2::features::Smg2Settings smg2_settings =
      smg2::features::LoadSmg2Settings(config.user_directory);
  if (!fs::is_regular_file(smg2::features::SettingsPath(config.user_directory),
                           ec)) {
    smg2::features::SaveSmg2Settings(config.user_directory, smg2_settings);
  }

  auto frontend_config =
      moderngekko::frontend::LoadConfig(config.user_directory, true);
  if (!frontend_config) {
    std::cerr << "invalid config.ini: " << frontend_config.error << '\n';
    return 2;
  }
  config.graphics.internal_resolution_scale = frontend_config.dolphin_scale;
  if (config.graphics.backend.empty())
    config.graphics.backend = frontend_config.graphics_backend;
  config.fullscreen = frontend_config.fullscreen;
  config.show_fps_in_title = frontend_config.show_fps_in_title;
  if (use_default_mods) {
    config.mod_directories.push_back(executable_directory / "Mods");
    config.mod_directories.push_back(config.user_directory / "Mods");
  }

  const auto inspected = moderngekko::InspectGame(config.game_root);
  if (!inspected) {
    std::cerr << "invalid game: " << inspected.error << '\n';
    return 2;
  }
  const std::string& disc_id = inspected.metadata->disc_id;
  if (disc_id != "SB4E01" && disc_id != "SB4P01" && disc_id != "SB4J01") {
    std::cerr << "unsupported disc ID: expected SB4E01, SB4P01, or SB4J01, got "
              << disc_id << '\n';
    return 2;
  }

  (void)require_module;
  config.allow_interpreter = false;
  const std::string module_name =
      "g" + inspected.metadata->disc_id + "_recomp" + LibrarySuffix();
  if (module_path.empty()) {
    if (const char* env = std::getenv("STATICRECOMP_MODULE"))
      module_path = env;
    else {
      const auto bundled = executable_directory / module_name;
      const auto user_module =
          config.user_directory / "StaticRecompModules" / module_name;
      if (fs::is_regular_file(bundled))
        module_path = bundled;
      else if (fs::is_regular_file(user_module)) {
        // A module from an older install (missing or different build stamp)
        // was compiled with older codegen/flags; rebuild it so upgrading
        // players get the current native build. If the rebuild fails (for
        // example offline with no cached compiler), refuse the old module:
        // it lacks code the current build no longer emulates, so the game
        // would stop at its first exception.
        const auto stamp_file = config.user_directory / "StaticRecompModules" /
                                ("g" + inspected.metadata->disc_id + "_recomp.stamp");
        bool current = true;
        if (!ModuleStampMatches(stamp_file)) {
          std::cout << "Native static-recomp module (" << module_name
                    << ") is from an older version; rebuilding with "
                       "SMG2RecompPrepare...\n"
                    << std::flush;
          if (!RunSiblingPrepare(executable_directory, config.user_directory,
                                 config.game_root) ||
              !ModuleStampMatches(stamp_file)) {
            std::cerr << "error: native module rebuild failed; the module "
                         "from the older version cannot run on this one.\n";
            current = false;
          }
        }
        if (current && fs::is_regular_file(user_module))
          module_path = user_module;
      } else {
        std::cout << "Native static-recomp module (" << module_name
                  << ") not found; running SMG2RecompPrepare...\n"
                  << std::flush;
        if (RunSiblingPrepare(executable_directory, config.user_directory,
                              config.game_root) &&
            fs::is_regular_file(user_module)) {
          module_path = user_module;
        }
      }
    }
  }
  if (module_path.empty()) {
    std::cerr << "error: required native static-recomp module not found ("
              << module_name
              << "). Run Easy Setup / SMG2RecompPrepare first, or check "
              << (config.user_directory / "Logs" / "static_recomp_build.log")
              << ".\n";
    return 1;
  }
  config.module =
      moderngekko::ModuleSource::DynamicPath(std::move(module_path));

#if defined(__linux__) || defined(_WIN32)
  if (!config.headless && config.graphics.backend.empty())
    config.graphics.backend = "Vulkan";
#endif

  const int effective_volume =
      requested_volume.value_or(smg2_settings.audio_volume);
  smg2::features::Smg2Settings effective_settings = smg2_settings;
  if (requested_aspect)
    effective_settings.aspect_ratio = *requested_aspect;
  if (requested_vsync)
    effective_settings.vsync = *requested_vsync;
  if (requested_anisotropy)
    effective_settings.anisotropy = *requested_anisotropy;
  if (requested_msaa)
    effective_settings.msaa = *requested_msaa;
  if (requested_show_fps)
    effective_settings.show_fps = *requested_show_fps;

  const smg2::controls::Preset active_preset =
      requested_preset.value_or(smg2::controls::Preset::Auto);

  if (netplay_menu && !netplay_role) {
    return moderngekko::frontend::RunSmg2NetplayMenu(
        std::move(config), std::move(frontend_config), active_preset,
        effective_settings, effective_volume);
  }

  if (netplay_role) {
    moderngekko::frontend::NetplayOptions options;
    options.role = *netplay_role;
    options.address = netplay_address.empty() ? frontend_config.netplay_address
                                              : netplay_address;
    options.port = netplay_port.value_or(frontend_config.netplay_port);
    options.nickname = netplay_nickname.empty()
                           ? frontend_config.netplay_nickname
                           : netplay_nickname;
    options.buffer = netplay_buffer.empty() ? frontend_config.netplay_buffer
                                            : netplay_buffer;
    if (!netplay_controllers.empty()) {
      options.controllers = netplay_controllers;
    } else {
      const auto connected = smg2::controls::ProbeConnectedGamepads();
      if (!connected.empty()) {
        options.controllers = {connected.front().device};
      } else {
        const auto existing =
            moderngekko::frontend::ReadConfiguredControllers(
                config.user_directory);
        if (!existing.empty())
          options.controllers = {existing.front()};
        else
          options.controllers = {smg2::controls::kKeyboardDevice};
      }
    }
    frontend_config.netplay_address = options.address;
    frontend_config.netplay_port = options.port;
    frontend_config.netplay_nickname = options.nickname;
    frontend_config.netplay_buffer = options.buffer;
    frontend_config.controllers = options.controllers;
    frontend_config.controller = options.controllers.front();
    std::string save_error;
    moderngekko::frontend::SaveConfig(config.user_directory, frontend_config,
                                      &save_error);
    return moderngekko::frontend::RunSmg2NetplayLobby(
        std::move(config), std::move(frontend_config), std::move(options),
        active_preset, effective_settings, effective_volume);
  }

  EnsureSmg2Wiimotes(config.user_directory, requested_preset, requested_costar,
                     auto_controllers);

  if (!config.load_state_path &&
      (resume_autosave_flag || smg2_settings.autosave_resume_on_start)) {
    if (const auto latest =
            smg2::features::FindLatestAutosave(config.user_directory)) {
      std::cout << "autosave: resuming " << PathToString(*latest) << '\n'
                << std::flush;
      config.load_state_path = *latest;
    }
  }

  const fs::path user_directory = config.user_directory;
  const bool headless = config.headless;
  const bool automated = !config.automation.directory.empty();
  const bool initial_muted = config.audio.mute;

  int effective_autosave_seconds = 0;
  const bool explicit_autosave_interval =
      requested_autosave_seconds.has_value() ||
      requested_autosave_minutes.has_value();
  if (no_autosave_flag) {
    effective_autosave_seconds = 0;
  } else if (requested_autosave_seconds) {
    effective_autosave_seconds = *requested_autosave_seconds;
  } else if (requested_autosave_minutes) {
    effective_autosave_seconds = *requested_autosave_minutes * 60;
  } else if (smg2_settings.autosave_enabled &&
             smg2_settings.autosave_interval_minutes > 0) {
    effective_autosave_seconds = smg2_settings.autosave_interval_minutes * 60;
  }
  const int effective_autosave_slots =
      requested_autosave_slots.value_or(smg2_settings.autosave_slots);
  const bool effective_native_backup_enabled =
      !no_autosave_flag && smg2_settings.native_backup_enabled;
  const int effective_native_backup_slots = smg2_settings.native_backup_slots;

  if (gxcore_path.empty()) {
    if (const char* env = std::getenv("SMG2_GXCORE"); env && *env)
      gxcore_path = StringToPath(env);
  }
  std::optional<GxLiveHost> gxcore_host;
  if (!gxcore_path.empty()) {
    gxcore_host.emplace();
    if (!gxcore_host->Load(gxcore_path))
      return 1;
  }

  // Initialize Recomp Achievements for Wii (safe no-op outside RecompLauncher).
  rl_ach_set_info("smg2-recomp", SMG2_VERSION);
  const int ach_connected = rl_ach_init("wii", ReadWiiRam, nullptr);
  if (config.load_state_path)
    rl_ach_casual("savestate");

  auto created = moderngekko::Runtime::Create(std::move(config));
  if (!created) {
    rl_ach_shutdown();
    std::cerr << "initialization failed: " << created.error->message << '\n';
    return 1;
  }
  std::cout << "audio backend: " << created.runtime->GetConfig().audio.backend
            << '\n'
            << std::flush;

  smg2::features::ApplyDisplayAndPacingSettings(effective_settings, headless);
  std::cout << "display: aspect=" << effective_settings.aspect_ratio
            << " vsync=" << (!headless && effective_settings.vsync ? "on" : "off")
            << " af=" << effective_settings.anisotropy << "x"
            << " msaa=" << (headless ? 1 : effective_settings.msaa) << "x"
            << " show_fps="
            << (!headless && effective_settings.show_fps ? "on" : "off")
            << " pacing=59.94Hz\n"
            << std::flush;

  smg2::features::VolumeController::ApplyAudioVolume(effective_volume,
                                                     initial_muted);
  if (initial_muted) {
    std::cout << "audio volume: muted (restore " << effective_volume << "%)\n"
              << std::flush;
  } else {
    std::cout << "audio volume: " << effective_volume << "%\n" << std::flush;
  }

  smg2::features::VolumeController volume_controller;
  if (!headless) {
    volume_controller.Start(user_directory, effective_volume, initial_muted);
  }

  const int runtime_savestate_seconds =
      (headless && !explicit_autosave_interval) ? 0 : effective_autosave_seconds;
  smg2::features::AutosaveManager autosave_manager;
  const bool start_autosave_manager = !headless ||
                                      effective_native_backup_enabled ||
                                      runtime_savestate_seconds > 0;
  if (start_autosave_manager) {
    if (effective_native_backup_enabled) {
      std::cout << "autosave: native Wii save backup enabled (slots="
                << effective_native_backup_slots << ")\n"
                << std::flush;
    }
    if (runtime_savestate_seconds > 0) {
      std::cout << "autosave: savestate every " << runtime_savestate_seconds
                << "s (slots=" << effective_autosave_slots << ")\n"
                << std::flush;
    }
    autosave_manager.Start(user_directory, runtime_savestate_seconds,
                           effective_autosave_slots,
                           [] { rl_ach_casual("savestate"); },
                           effective_native_backup_enabled,
                           effective_native_backup_slots,
                           disc_id);
  }

  std::once_flag stop_features_once;
  auto stop_features = [&] {
    std::call_once(stop_features_once, [&] {
      autosave_manager.Stop();
      volume_controller.Stop();
    });
  };

  std::signal(SIGINT, HandleStopSignal);
  std::signal(SIGTERM, HandleStopSignal);
  std::jthread signal_watcher([&](std::stop_token stop_token) {
    while (!stop_token.stop_requested()) {
      if (s_stop_requested) {
        s_stop_requested = 0;
        stop_features();
        created.runtime->RequestStop();
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  });

  // Poll Recomp Achievements at ~60 Hz while the game runs.
  std::jthread ach_poller([ach_connected](std::stop_token stop_token) {
    if (!ach_connected && !std::getenv("RL_ACH_TEST"))
      return;
    while (!stop_token.stop_requested()) {
      rl_ach_frame();
      std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
  });

  if (gxcore_host) {
    gxcore_host->Attach(created.runtime.get(),
                        created.runtime->GetWindowTitle() + " (gxcore)",
                        !headless && effective_settings.vsync);
  }

#if defined(_WIN32)
  // SMG2_PROF=<prefix>: sampling profiler (see smg2_prof.hpp).
  smg2::prof::Sampler sampler;
  sampler.Start([&gxcore_host]() -> std::uint64_t {
    return gxcore_host ? gxcore_host->FramesPresented() : 0;
  });
#endif
  const moderngekko::RuntimeRunResult result = created.runtime->Run();
#if defined(_WIN32)
  sampler.Stop();
#endif
  if (gxcore_host)
    gxcore_host->Detach();
  stop_features();
  smg2::features::DetachDolphinNoGuiWindowProc(headless);
  ach_poller.request_stop();
  ach_poller.join();
  signal_watcher.request_stop();
  rl_ach_shutdown();
  if (result.error) {
    std::cerr << "runtime failed: " << result.error->message << '\n';
    if (!headless && !automated) {
      const std::string text =
          "Super Mario Galaxy 2 had to stop.\n\n" + result.error->message +
          "\n\nPlease report this with the file " +
          (user_directory / "Logs" / "static_recomp_report.json").string();
      SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Super Mario Galaxy 2 Recompiled",
                               text.c_str(), nullptr);
    }
    return 1;
  }
  return 0;
}

void PinProcessToLargestCache(int argc, char** argv) {
  bool enabled = moderngekko::frontend::AffinityEnabled(
      std::getenv("MODERNGEKKO_CACHE_AFFINITY"));
  for (int i = 1; i < argc; i++) {
    const std::string_view arg(argv[i]);
    if (arg == "--cache-affinity")
      enabled = true;
    else if (arg == "--no-cache-affinity")
      enabled = false;
  }
  if (!enabled)
    return;
#if defined(_WIN32)
  DWORD length = 0;
  GetLogicalProcessorInformationEx(RelationCache, nullptr, &length);
  if (length == 0)
    return;
  std::vector<char> buffer(length);
  if (!GetLogicalProcessorInformationEx(
          RelationCache,
          reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(
              buffer.data()),
          &length))
    return;
  const moderngekko::frontend::CacheDomain domain =
      moderngekko::frontend::LargestSharedCache(buffer.data(), length);
  if (domain)
    moderngekko::frontend::ApplyCacheDomain(GetCurrentProcess(), domain);
#elif defined(__linux__)
  const moderngekko::frontend::CacheDomain domain =
      moderngekko::frontend::LargestSharedCache();
  if (domain)
    moderngekko::frontend::ApplyCacheDomain(0, domain);
#endif
}
}  // namespace

int main(int argc, char** argv) {
  try {
    PinProcessToLargestCache(argc, argv);
    return RunMain(argc, argv);
  } catch (const std::exception& error) {
    std::cerr << "fatal error: " << error.what() << '\n';
  } catch (...) {
    std::cerr << "fatal error: unknown exception\n";
  }
  return 1;
}
