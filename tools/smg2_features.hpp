#pragma once

// Super Mario Galaxy 2 (SB4E01 / SB4P01 / SB4J01) Quality-of-Life Features:
//   1. Persistent user settings ({user_dir}/smg2.ini):
//      - [Audio]    volume (0..100, default 100)
//      - [Display]  aspect_ratio (auto|16:9|4:3|21:9|32:9|stretch, default auto),
//                   vsync (default true), anisotropy (1|2|4|8|16, default 16),
//                   msaa (1|2|4|8, default 1), show_fps (default false)
//      - [Autosave] native_backup_enabled (default true), native_backup_slots (1..20, default 5),
//                   enabled (default false — opt-in savestate checkpoints),
//                   interval_minutes (0..60, default 0), slots (1..10, default 3),
//                   resume_on_start (default false)
//   2. Live Audio Volume & Mute Controller (Dolphin Config + SoundStream + OSD):
//      - Ctrl+Up / Ctrl+= / Ctrl+Numpad+ : Volume +5% (unmutes if muted)
//      - Ctrl+Down / Ctrl+- / Ctrl+Numpad- : Volume -5%
//      - Ctrl+M : Toggle mute (remembers last non-zero volume)
//   3. Native Wii Save Backup Watcher & Optional Savestate / Quick-Save Manager:
//      - Primary (default ON, Hardcore Achievements safe): watches SMG2's native Wii NAND save
//        {user_dir}/Wii/title/00010000/<title_id_hex>/data/GameData.bin (53423445 USA,
//        53423450 Europe, 5342344a Japan) and copies rolling backups to
//        {user_dir}/SaveBackups/GameData_1.bin .. GameData_<slots>.bin on every in-game save.
//      - Secondary (default OFF / opt-in): periodic Dolphin savestates in
//        {user_dir}/StateSaves/autosave_1.sav .. autosave_<slots>.sav on active Running time.
//      - F5 : Quick-save to StateSaves/quicksave.sav
//      - F9 : Quick-load from StateSaves/quicksave.sav (invokes casual callback)
//
// NOTE: Intentionally avoids SDL_Init/SDL_Quit so Vulkan teardown on Windows
// cannot trigger 0xC000041D. Hotkeys use foreground-window-gated Win32 polling.

#include "AudioCommon/AudioCommon.h"
#include "Common/Config/Config.h"
#include "Core/Config/GraphicsSettings.h"
#include "Core/Config/MainSettings.h"
#include "Core/Config/SYSCONFSettings.h"
#include "Core/Core.h"
#include "Core/State.h"
#include "Core/System.h"
#include "VideoCommon/OnScreenDisplay.h"
#include "VideoCommon/VideoConfig.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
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
#endif

namespace smg2::features {

inline constexpr const char* kSettingsFileName = "smg2.ini";
inline constexpr int kVolumeStep = 5;
inline constexpr int kMinVolume = 0;
inline constexpr int kMaxVolume = 100;
inline constexpr int kMinNativeBackupSlots = 1;
inline constexpr int kMaxNativeBackupSlots = 20;
inline constexpr int kMinAutosaveIntervalMinutes = 0;
inline constexpr int kMaxAutosaveIntervalMinutes = 60;
inline constexpr int kMinAutosaveSlots = 1;
inline constexpr int kMaxAutosaveSlots = 10;

struct Smg2Settings {
  int audio_volume = 100;                  // [Audio] volume (0..100)
  std::string aspect_ratio = "auto";       // [Display] aspect_ratio (auto|16:9|4:3|21:9|32:9|stretch)
  bool vsync = false;                      // [Display] vsync (default false to prevent FIFO half-refresh pacing drops)
  int anisotropy = 16;                     // [Display] anisotropy (1|2|4|8|16, default 16)
  int msaa = 1;                            // [Display] msaa (1|2|4|8, default 1)
  bool show_fps = false;                   // [Display] show_fps (default false)
  bool native_backup_enabled = true;       // [Autosave] native_backup_enabled (default true)
  int native_backup_slots = 5;             // [Autosave] native_backup_slots (1..20, default 5)
  bool autosave_enabled = false;           // [Autosave] enabled (default false; opt-in savestates)
  int autosave_interval_minutes = 0;       // [Autosave] interval_minutes (0..60, default 0)
  int autosave_slots = 3;                  // [Autosave] slots (1..10, default 3)
  bool autosave_resume_on_start = false;   // [Autosave] resume_on_start (default false)
};

namespace detail {

inline std::mutex& SettingsFileMutex() {
  static std::mutex mutex;
  return mutex;
}

inline std::string PathToUtf8(const std::filesystem::path& path) {
  const auto u8 = path.u8string();
  return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

inline std::string_view TrimAscii(std::string_view s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
    s.remove_prefix(1);
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
    s.remove_suffix(1);
  return s;
}

inline std::string LowerAscii(std::string_view s) {
  std::string out(s);
  std::ranges::transform(out, out.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

inline std::string_view StripInlineComment(std::string_view s) {
  const std::size_t pos = s.find_first_of("#;");
  if (pos != std::string_view::npos)
    s = s.substr(0, pos);
  return TrimAscii(s);
}

inline std::optional<int> ParseInt(std::string_view s) {
  s = TrimAscii(s);
  if (s.empty())
    return std::nullopt;
  int value = 0;
  const auto res = std::from_chars(s.data(), s.data() + s.size(), value);
  if (res.ec != std::errc{} || res.ptr != s.data() + s.size())
    return std::nullopt;
  return value;
}

inline std::optional<bool> ParseBool(std::string_view s) {
  const std::string lower = LowerAscii(TrimAscii(s));
  if (lower == "true" || lower == "1" || lower == "yes" || lower == "on")
    return true;
  if (lower == "false" || lower == "0" || lower == "no" || lower == "off")
    return false;
  return std::nullopt;
}

inline std::optional<std::string> ParseAspectRatio(std::string_view s) {
  const std::string lower = LowerAscii(TrimAscii(s));
  if (lower == "auto" || lower == "16:9" || lower == "4:3" || lower == "21:9" ||
      lower == "32:9" || lower == "stretch") {
    return lower;
  }
  return std::nullopt;
}

inline std::string NormalizeAspectRatio(std::string_view s) {
  return ParseAspectRatio(s).value_or("auto");
}

inline int ClampAnisotropy(int value) {
  if (value <= 1)
    return 1;
  if (value <= 2)
    return 2;
  if (value <= 4)
    return 4;
  if (value <= 8)
    return 8;
  return 16;
}

inline bool IsValidAnisotropy(int value) {
  return value == 1 || value == 2 || value == 4 || value == 8 || value == 16;
}

inline int ClampMsaa(int value) {
  if (value <= 1)
    return 1;
  if (value <= 2)
    return 2;
  if (value <= 4)
    return 4;
  return 8;
}

inline bool IsValidMsaa(int value) {
  return value == 1 || value == 2 || value == 4 || value == 8;
}

inline Smg2Settings ClampSettings(Smg2Settings s) {
  s.audio_volume = std::clamp(s.audio_volume, kMinVolume, kMaxVolume);
  s.aspect_ratio = NormalizeAspectRatio(s.aspect_ratio);
  s.anisotropy = ClampAnisotropy(s.anisotropy);
  s.msaa = ClampMsaa(s.msaa);
  s.native_backup_slots =
      std::clamp(s.native_backup_slots, kMinNativeBackupSlots, kMaxNativeBackupSlots);
  s.autosave_interval_minutes =
      std::clamp(s.autosave_interval_minutes, kMinAutosaveIntervalMinutes,
                 kMaxAutosaveIntervalMinutes);
  s.autosave_slots = std::clamp(s.autosave_slots, kMinAutosaveSlots, kMaxAutosaveSlots);
  return s;
}

inline bool IsProcessWindowForeground() {
#if defined(_WIN32)
  HWND fg = GetForegroundWindow();
  if (!fg)
    return false;
  DWORD fg_pid = 0;
  GetWindowThreadProcessId(fg, &fg_pid);
  return fg_pid == GetCurrentProcessId();
#else
  return false;
#endif
}

inline bool IsKeyDown(int vk) {
#if defined(_WIN32)
  return (GetAsyncKeyState(vk) & 0x8000) != 0;
#else
  (void)vk;
  return false;
#endif
}

inline std::optional<int> ParseNumberedFile(std::string_view filename,
                                            std::string_view prefix,
                                            std::string_view suffix) {
  if (filename.size() <= prefix.size() + suffix.size())
    return std::nullopt;
  if (!filename.starts_with(prefix) || !filename.ends_with(suffix))
    return std::nullopt;
  const std::string_view num_part =
      filename.substr(prefix.size(), filename.size() - prefix.size() - suffix.size());
  for (char c : num_part) {
    if (!std::isdigit(static_cast<unsigned char>(c)))
      return std::nullopt;
  }
  const auto parsed = ParseInt(num_part);
  if (!parsed || *parsed <= 0)
    return std::nullopt;
  return *parsed;
}

inline std::optional<int> ParseAutosaveSlotNumber(std::string_view filename) {
  return ParseNumberedFile(filename, "autosave_", ".sav");
}

inline std::optional<int> ParseNativeBackupSlotNumber(std::string_view filename) {
  return ParseNumberedFile(filename, "GameData_", ".bin");
}

inline bool ReadFileBytes(const std::filesystem::path& path,
                          std::vector<std::uint8_t>& out_bytes) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in)
    return false;
  const std::streamoff size = in.tellg();
  if (size <= 0)
    return false;
  out_bytes.resize(static_cast<std::size_t>(size));
  in.seekg(0);
  if (!in.read(reinterpret_cast<char*>(out_bytes.data()), size)) {
    out_bytes.clear();
    return false;
  }
  return true;
}

inline bool WriteFileAtomic(const std::filesystem::path& target,
                            const std::vector<std::uint8_t>& bytes) {
  std::error_code ec;
  std::filesystem::create_directories(target.parent_path(), ec);
  if (ec)
    return false;

  std::filesystem::path tmp = target;
  tmp += ".tmp";
  std::filesystem::remove(tmp, ec);
  ec.clear();

  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out || !out.write(reinterpret_cast<const char*>(bytes.data()),
                           static_cast<std::streamsize>(bytes.size()))) {
      std::filesystem::remove(tmp, ec);
      return false;
    }
    out.flush();
    if (!out) {
      std::filesystem::remove(tmp, ec);
      return false;
    }
  }

#if defined(_WIN32)
  if (!MoveFileExW(tmp.c_str(), target.c_str(),
                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    std::filesystem::remove(tmp, ec);
    return false;
  }
  return true;
#else
  std::filesystem::rename(tmp, target, ec);
  if (ec) {
    std::filesystem::remove(tmp, ec);
    return false;
  }
  return true;
#endif
}

inline Smg2Settings LoadSmg2SettingsUnlocked(const std::filesystem::path& user_dir) {
  Smg2Settings settings;
  const std::filesystem::path ini_path = user_dir / kSettingsFileName;
  std::ifstream in(ini_path);
  if (!in)
    return settings;

  std::string section;
  std::string line;
  bool first_line = true;
  while (std::getline(in, line)) {
    if (first_line) {
      first_line = false;
      if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
          static_cast<unsigned char>(line[1]) == 0xBB &&
          static_cast<unsigned char>(line[2]) == 0xBF) {
        line.erase(0, 3);
      }
    }

    std::string_view view = TrimAscii(line);
    if (view.empty() || view.front() == '#' || view.front() == ';')
      continue;

    if (view.front() == '[') {
      const std::size_t close = view.find(']');
      if (close != std::string_view::npos)
        section = LowerAscii(TrimAscii(view.substr(1, close - 1)));
      continue;
    }

    const std::size_t eq = view.find('=');
    if (eq == std::string_view::npos)
      continue;

    const std::string key = LowerAscii(TrimAscii(view.substr(0, eq)));
    const std::string_view val = StripInlineComment(view.substr(eq + 1));

    if (section == "audio") {
      if (key == "volume") {
        if (const auto v = ParseInt(val))
          settings.audio_volume = *v;
      }
    } else if (section == "display") {
      if (key == "aspect_ratio") {
        if (const auto ar = ParseAspectRatio(val))
          settings.aspect_ratio = *ar;
      } else if (key == "vsync") {
        if (const auto b = ParseBool(val))
          settings.vsync = *b;
      } else if (key == "anisotropy") {
        if (const auto v = ParseInt(val))
          settings.anisotropy = *v;
      } else if (key == "msaa") {
        if (const auto v = ParseInt(val))
          settings.msaa = *v;
      } else if (key == "show_fps") {
        if (const auto b = ParseBool(val))
          settings.show_fps = *b;
      }
    } else if (section == "autosave") {
      if (key == "native_backup_enabled") {
        if (const auto b = ParseBool(val))
          settings.native_backup_enabled = *b;
      } else if (key == "native_backup_slots") {
        if (const auto v = ParseInt(val))
          settings.native_backup_slots = *v;
      } else if (key == "enabled") {
        if (const auto b = ParseBool(val))
          settings.autosave_enabled = *b;
      } else if (key == "interval_minutes") {
        if (const auto v = ParseInt(val))
          settings.autosave_interval_minutes = *v;
      } else if (key == "slots") {
        if (const auto v = ParseInt(val))
          settings.autosave_slots = *v;
      } else if (key == "resume_on_start") {
        if (const auto b = ParseBool(val))
          settings.autosave_resume_on_start = *b;
      }
    }
  }

  return ClampSettings(settings);
}

inline bool SaveSmg2SettingsUnlocked(const std::filesystem::path& user_dir,
                                     const Smg2Settings& raw_settings) {
  const Smg2Settings s = ClampSettings(raw_settings);
  std::error_code ec;
  std::filesystem::create_directories(user_dir, ec);
  if (ec)
    return false;

  const std::filesystem::path ini_path = user_dir / kSettingsFileName;
  std::ofstream out(ini_path, std::ios::trunc);
  if (!out)
    return false;

  out << "# Super Mario Galaxy 2 Recompiled - User Settings\n\n"
      << "[Audio]\n"
      << "volume = " << s.audio_volume << "\n\n"
      << "[Display]\n"
      << "aspect_ratio = " << s.aspect_ratio << "\n"
      << "vsync = " << (s.vsync ? "true" : "false") << "\n"
      << "anisotropy = " << s.anisotropy << "\n"
      << "msaa = " << s.msaa << "\n"
      << "show_fps = " << (s.show_fps ? "true" : "false") << "\n\n"
      << "[Autosave]\n"
      << "native_backup_enabled = " << (s.native_backup_enabled ? "true" : "false") << "\n"
      << "native_backup_slots = " << s.native_backup_slots << "\n"
      << "enabled = " << (s.autosave_enabled ? "true" : "false") << "\n"
      << "interval_minutes = " << s.autosave_interval_minutes << "\n"
      << "slots = " << s.autosave_slots << "\n"
      << "resume_on_start = " << (s.autosave_resume_on_start ? "true" : "false") << "\n";

  return static_cast<bool>(out);
}

}  // namespace detail

inline std::optional<std::string> ParseAspectRatio(std::string_view s) {
  return detail::ParseAspectRatio(s);
}

inline bool IsValidAnisotropy(int value) {
  return detail::IsValidAnisotropy(value);
}

inline bool IsValidMsaa(int value) {
  return detail::IsValidMsaa(value);
}

inline std::filesystem::path SettingsPath(const std::filesystem::path& user_dir) {
  return user_dir / kSettingsFileName;
}

inline Smg2Settings LoadSmg2Settings(const std::filesystem::path& user_dir) {
  std::lock_guard lock(detail::SettingsFileMutex());
  return detail::LoadSmg2SettingsUnlocked(user_dir);
}

inline bool SaveSmg2Settings(const std::filesystem::path& user_dir,
                             const Smg2Settings& settings) {
  std::lock_guard lock(detail::SettingsFileMutex());
  return detail::SaveSmg2SettingsUnlocked(user_dir, settings);
}

// Applies volume (0..100) and mute state to Dolphin's config layers and active SoundStream.
inline void ApplyAudioVolume(int volume, bool muted) {
  const int clamped = std::clamp(volume, kMinVolume, kMaxVolume);

  if (Config::GetLayer(Config::LayerType::Base)) {
    Config::SetBase(Config::MAIN_AUDIO_VOLUME, clamped);
    Config::SetBase(Config::MAIN_AUDIO_MUTED, muted);
  }
  if (Config::GetLayer(Config::LayerType::CurrentRun)) {
    Config::SetCurrent(Config::MAIN_AUDIO_VOLUME, clamped);
    Config::SetCurrent(Config::MAIN_AUDIO_MUTED, muted);
  }

  auto& system = Core::System::GetInstance();
  if (Core::IsRunning(system)) {
    AudioCommon::UpdateSoundStream(system);
  } else if (SoundStream* stream = system.GetSoundStream()) {
    stream->SetVolume(muted ? 0 : clamped);
  }
}

inline AnisotropicFilteringMode ToAnisotropicFilteringMode(int anisotropy) {
  switch (detail::ClampAnisotropy(anisotropy)) {
  case 1:
    return AnisotropicFilteringMode::Force1x;
  case 2:
    return AnisotropicFilteringMode::Force2x;
  case 4:
    return AnisotropicFilteringMode::Force4x;
  case 8:
    return AnisotropicFilteringMode::Force8x;
  case 16:
  default:
    return AnisotropicFilteringMode::Force16x;
  }
}

// Enforces rock-solid 59.94 Hz frame pacing and applies aspect ratio, widescreen,
// VSync, MSAA, anisotropic filtering, and FPS overlay settings to Dolphin config.
inline void ApplyDisplayAndPacingSettings(const Smg2Settings& raw_settings, bool headless) {
  const Smg2Settings s = detail::ClampSettings(raw_settings);
  const bool has_base = static_cast<bool>(Config::GetLayer(Config::LayerType::Base));
  const bool has_current = static_cast<bool>(Config::GetLayer(Config::LayerType::CurrentRun));
  const auto set_both = [&](const auto& info, const auto& value) {
    if (has_base)
      Config::SetBase(info, value);
    if (has_current)
      Config::SetCurrent(info, value);
  };

  // Lock 59.94 Hz physics pacing, smooth audio, and open-area Vulkan readback.
  set_both(Config::MAIN_FAST_DISC_SPEED, false);
  set_both(Config::MAIN_EMULATION_SPEED, 1.0f);
  set_both(Config::MAIN_SYNC_ON_SKIP_IDLE, true);
  set_both(Config::MAIN_PRECISION_FRAME_TIMING, true);
  set_both(Config::MAIN_AUDIO_FILL_GAPS, true);
  set_both(Config::MAIN_AUDIO_PRESERVE_PITCH, false);
  set_both(Config::MAIN_AUDIO_BUFFER_SIZE, 100);
  set_both(Config::GFX_HACK_IMMEDIATE_XFB, false);
  set_both(Config::GFX_HACK_EFB_ACCESS_TILE_SIZE, 0);
  set_both(Config::GFX_SHADER_COMPILER_THREADS, 2);
  set_both(Config::GFX_SHADER_PRECOMPILER_THREADS, -1);

  // Aspect ratio & Wii widescreen flag.
  if (s.aspect_ratio == "16:9") {
    set_both(Config::SYSCONF_WIDESCREEN, true);
    set_both(Config::GFX_ASPECT_RATIO, AspectMode::ForceWide);
    set_both(Config::GFX_WIDESCREEN_HACK, false);
  } else if (s.aspect_ratio == "4:3") {
    set_both(Config::SYSCONF_WIDESCREEN, false);
    set_both(Config::GFX_ASPECT_RATIO, AspectMode::ForceStandard);
    set_both(Config::GFX_WIDESCREEN_HACK, false);
  } else if (s.aspect_ratio == "21:9") {
    set_both(Config::SYSCONF_WIDESCREEN, true);
    set_both(Config::GFX_ASPECT_RATIO, AspectMode::Custom);
    set_both(Config::GFX_CUSTOM_ASPECT_RATIO_WIDTH, 21);
    set_both(Config::GFX_CUSTOM_ASPECT_RATIO_HEIGHT, 9);
    set_both(Config::GFX_WIDESCREEN_HACK, true);
  } else if (s.aspect_ratio == "32:9") {
    set_both(Config::SYSCONF_WIDESCREEN, true);
    set_both(Config::GFX_ASPECT_RATIO, AspectMode::Custom);
    set_both(Config::GFX_CUSTOM_ASPECT_RATIO_WIDTH, 32);
    set_both(Config::GFX_CUSTOM_ASPECT_RATIO_HEIGHT, 9);
    set_both(Config::GFX_WIDESCREEN_HACK, true);
  } else if (s.aspect_ratio == "stretch") {
    set_both(Config::SYSCONF_WIDESCREEN, true);
    set_both(Config::GFX_ASPECT_RATIO, AspectMode::Stretch);
    set_both(Config::GFX_WIDESCREEN_HACK, false);
  } else {
    set_both(Config::SYSCONF_WIDESCREEN, true);
    set_both(Config::GFX_ASPECT_RATIO, AspectMode::Auto);
    set_both(Config::GFX_WIDESCREEN_HACK, false);
  }

  set_both(Config::GFX_VSYNC, !headless && s.vsync);
  set_both(Config::GFX_SHOW_FPS, !headless && s.show_fps);
  set_both(Config::GFX_MSAA, headless ? 1u : static_cast<u32>(s.msaa));
  set_both(Config::GFX_ENHANCE_MAX_ANISOTROPY, ToAnisotropicFilteringMode(s.anisotropy));
}

class VolumeController {
public:
  VolumeController() = default;
  ~VolumeController() { Stop(); }

  VolumeController(const VolumeController&) = delete;
  VolumeController& operator=(const VolumeController&) = delete;
  VolumeController(VolumeController&&) = delete;
  VolumeController& operator=(VolumeController&&) = delete;

  static void ApplyAudioVolume(int volume, bool muted) {
    smg2::features::ApplyAudioVolume(volume, muted);
  }

  void Start(const std::filesystem::path& user_dir, int initial_volume,
             bool initial_muted = false) {
    Stop();
    const int clamped = std::clamp(initial_volume, kMinVolume, kMaxVolume);
    {
      std::lock_guard lock(state_mutex_);
      user_dir_ = user_dir;
      volume_ = clamped;
      last_nonzero_volume_ = (clamped > 0) ? clamped : 100;
      muted_ = initial_muted;
    }

    ApplyAudioVolume(clamped, initial_muted);

    thread_ = std::jthread([this](std::stop_token stop_token) { RunLoop(stop_token); });
  }

  void Stop() {
    if (thread_.joinable()) {
      thread_.request_stop();
      thread_.join();
    }
  }

  int CurrentVolume() const {
    std::lock_guard lock(state_mutex_);
    return volume_;
  }

  bool IsMuted() const {
    std::lock_guard lock(state_mutex_);
    return muted_;
  }

private:
  void PersistVolume(const std::filesystem::path& user_dir, int volume) {
    if (user_dir.empty())
      return;
    std::lock_guard lock(detail::SettingsFileMutex());
    Smg2Settings current = detail::LoadSmg2SettingsUnlocked(user_dir);
    current.audio_volume = std::clamp(volume, kMinVolume, kMaxVolume);
    detail::SaveSmg2SettingsUnlocked(user_dir, current);
  }

  void RunLoop(std::stop_token stop_token) {
    bool applied_on_running = false;
    bool prev_up = false;
    bool prev_down = false;
    bool prev_mute = false;

    while (!stop_token.stop_requested()) {
      auto& system = Core::System::GetInstance();
      const bool core_running = Core::GetState(system) == Core::State::Running;

      if (core_running && !applied_on_running) {
        int vol = 100;
        bool muted = false;
        {
          std::lock_guard lock(state_mutex_);
          vol = volume_;
          muted = muted_;
        }
        ApplyAudioVolume(vol, muted);
        applied_on_running = true;
      }

#if defined(_WIN32)
      const bool ctrl_down = detail::IsKeyDown(VK_CONTROL);
      const bool up_down = ctrl_down && (detail::IsKeyDown(VK_UP) ||
                                         detail::IsKeyDown(VK_OEM_PLUS) ||
                                         detail::IsKeyDown(VK_ADD));
      const bool down_down = ctrl_down && (detail::IsKeyDown(VK_DOWN) ||
                                           detail::IsKeyDown(VK_OEM_MINUS) ||
                                           detail::IsKeyDown(VK_SUBTRACT));
      const bool mute_down = ctrl_down && detail::IsKeyDown('M');

      const bool active = core_running && detail::IsProcessWindowForeground();
      if (active) {
        bool changed = false;
        int new_volume = 100;
        bool new_muted = false;
        std::filesystem::path dir_copy;

        if (up_down && !prev_up) {
          std::lock_guard lock(state_mutex_);
          if (muted_) {
            muted_ = false;
            if (volume_ <= 0)
              volume_ = last_nonzero_volume_;
          }
          volume_ = std::clamp(volume_ + kVolumeStep, kMinVolume, kMaxVolume);
          if (volume_ > 0)
            last_nonzero_volume_ = volume_;
          new_volume = volume_;
          new_muted = muted_;
          dir_copy = user_dir_;
          changed = true;
        } else if (down_down && !prev_down) {
          std::lock_guard lock(state_mutex_);
          muted_ = false;
          volume_ = std::clamp(volume_ - kVolumeStep, kMinVolume, kMaxVolume);
          if (volume_ > 0)
            last_nonzero_volume_ = volume_;
          new_volume = volume_;
          new_muted = muted_;
          dir_copy = user_dir_;
          changed = true;
        } else if (mute_down && !prev_mute) {
          std::lock_guard lock(state_mutex_);
          if (muted_ || volume_ == 0) {
            muted_ = false;
            if (volume_ == 0)
              volume_ = (last_nonzero_volume_ > 0) ? last_nonzero_volume_ : 100;
          } else {
            last_nonzero_volume_ = volume_;
            muted_ = true;
          }
          new_volume = volume_;
          new_muted = muted_;
          dir_copy = user_dir_;
          changed = true;
        }

        if (changed) {
          ApplyAudioVolume(new_volume, new_muted);
          PersistVolume(dir_copy, new_volume);
          if (new_muted) {
            OSD::AddMessage("Volume: Muted", OSD::Duration::SHORT, OSD::Color::CYAN);
          } else {
            OSD::AddMessage("Volume: " + std::to_string(new_volume) + "%",
                            OSD::Duration::SHORT, OSD::Color::CYAN);
          }
        }
      }

      prev_up = up_down;
      prev_down = down_down;
      prev_mute = mute_down;
#else
      (void)prev_up;
      (void)prev_down;
      (void)prev_mute;
#endif

      std::this_thread::sleep_for(std::chrono::milliseconds(40));
    }
  }

  mutable std::mutex state_mutex_;
  std::filesystem::path user_dir_;
  std::string disc_id_ = "SB4E01";
  int volume_ = 100;
  int last_nonzero_volume_ = 100;
  bool muted_ = false;
  std::jthread thread_;
};

// Returns the newest non-empty {user_dir}/StateSaves/autosave_*.sav file, if any.
inline std::optional<std::filesystem::path> FindLatestAutosave(
    const std::filesystem::path& user_dir) {
  const std::filesystem::path state_dir = user_dir / "StateSaves";
  std::error_code ec;
  if (!std::filesystem::is_directory(state_dir, ec))
    return std::nullopt;

  std::optional<std::filesystem::path> newest_path;
  std::filesystem::file_time_type newest_time{};

  for (const auto& entry : std::filesystem::directory_iterator(state_dir, ec)) {
    if (ec)
      break;
    std::error_code file_ec;
    if (!entry.is_regular_file(file_ec) || file_ec)
      continue;
    const std::string filename = detail::PathToUtf8(entry.path().filename());
    if (!detail::ParseAutosaveSlotNumber(filename))
      continue;
    const auto size = entry.file_size(file_ec);
    if (file_ec || size == 0)
      continue;
    const auto mtime = entry.last_write_time(file_ec);
    if (file_ec)
      continue;
    if (!newest_path || mtime > newest_time) {
      newest_time = mtime;
      newest_path = entry.path();
    }
  }

  return newest_path;
}

// Returns the newest non-empty {user_dir}/SaveBackups/GameData_*.bin file, if any.
inline std::optional<std::filesystem::path> FindLatestNativeBackup(
    const std::filesystem::path& user_dir) {
  const std::filesystem::path backup_dir = user_dir / "SaveBackups";
  std::error_code ec;
  if (!std::filesystem::is_directory(backup_dir, ec))
    return std::nullopt;

  std::optional<std::filesystem::path> newest_path;
  std::filesystem::file_time_type newest_time{};

  for (const auto& entry : std::filesystem::directory_iterator(backup_dir, ec)) {
    if (ec)
      break;
    std::error_code file_ec;
    if (!entry.is_regular_file(file_ec) || file_ec)
      continue;
    const std::string filename = detail::PathToUtf8(entry.path().filename());
    if (!detail::ParseNativeBackupSlotNumber(filename))
      continue;
    const auto size = entry.file_size(file_ec);
    if (file_ec || size == 0)
      continue;
    const auto mtime = entry.last_write_time(file_ec);
    if (file_ec)
      continue;
    if (!newest_path || mtime > newest_time) {
      newest_time = mtime;
      newest_path = entry.path();
    }
  }

  return newest_path;
}

class AutosaveManager {
public:
  using LoadSavestateCallback = std::function<void()>;

  AutosaveManager() = default;
  ~AutosaveManager() { Stop(); }

  AutosaveManager(const AutosaveManager&) = delete;
  AutosaveManager& operator=(const AutosaveManager&) = delete;
  AutosaveManager(AutosaveManager&&) = delete;
  AutosaveManager& operator=(AutosaveManager&&) = delete;

  static std::optional<std::filesystem::path> FindLatestAutosave(
      const std::filesystem::path& user_dir) {
    return smg2::features::FindLatestAutosave(user_dir);
  }

  static std::optional<std::filesystem::path> FindLatestNativeBackup(
      const std::filesystem::path& user_dir) {
    return smg2::features::FindLatestNativeBackup(user_dir);
  }

  static std::string WiiTitleIdHex(std::string_view disc_id) {
    static constexpr char kHex[] = "0123456789abcdef";
    const std::string_view effective = (disc_id.size() >= 4) ? disc_id.substr(0, 4) : "SB4E";
    std::string hex;
    hex.reserve(8);
    for (std::size_t i = 0; i < 4; ++i) {
      const auto b = static_cast<unsigned char>(effective[i]);
      hex.push_back(kHex[(b >> 4) & 0x0Fu]);
      hex.push_back(kHex[b & 0x0Fu]);
    }
    return hex;
  }

  static std::filesystem::path NativeSavePath(const std::filesystem::path& user_dir,
                                              std::string_view disc_id = "SB4E01") {
    return user_dir / "Wii" / "title" / "00010000" / WiiTitleIdHex(disc_id) / "data" /
           "GameData.bin";
  }

  static std::filesystem::path NativeBackupDir(const std::filesystem::path& user_dir) {
    return user_dir / "SaveBackups";
  }

  static std::filesystem::path NativeBackupSlotPath(const std::filesystem::path& user_dir,
                                                    int slot) {
    return NativeBackupDir(user_dir) / ("GameData_" + std::to_string(slot) + ".bin");
  }

  static std::filesystem::path QuicksavePath(const std::filesystem::path& user_dir) {
    return user_dir / "StateSaves" / "quicksave.sav";
  }

  static std::filesystem::path AutosaveSlotPath(const std::filesystem::path& user_dir,
                                                int slot) {
    return user_dir / "StateSaves" / ("autosave_" + std::to_string(slot) + ".sav");
  }

  void Start(const std::filesystem::path& user_dir,
             int savestate_interval_seconds,
             int savestate_slots,
             LoadSavestateCallback on_load_savestate_callback = {},
             bool native_backup_enabled = true,
             int native_backup_slots = 5,
             std::string disc_id = "SB4E01") {
    Stop();
    user_dir_ = user_dir;
    disc_id_ = (disc_id.size() >= 4) ? std::move(disc_id) : std::string("SB4E01");
    interval_seconds_ = std::max(savestate_interval_seconds, 0);
    slots_ = std::clamp(savestate_slots, kMinAutosaveSlots, kMaxAutosaveSlots);
    on_load_savestate_callback_ = std::move(on_load_savestate_callback);
    native_backup_enabled_ = native_backup_enabled;
    native_backup_slots_ =
        std::clamp(native_backup_slots, kMinNativeBackupSlots, kMaxNativeBackupSlots);

    thread_ = std::jthread([this](std::stop_token stop_token) { RunLoop(stop_token); });
  }

  void Stop() {
    if (thread_.joinable()) {
      thread_.request_stop();
      thread_.join();
    }
  }

private:
  struct FileSnapshot {
    bool exists = false;
    std::uintmax_t size = 0;
    std::filesystem::file_time_type mtime{};
  };

  static FileSnapshot InspectFile(const std::filesystem::path& path) {
    FileSnapshot snap;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec)
      return snap;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec)
      return snap;
    const auto mtime = std::filesystem::last_write_time(path, ec);
    if (ec)
      return snap;
    snap.exists = true;
    snap.size = size;
    snap.mtime = mtime;
    return snap;
  }

  int DetermineInitialSlot() const {
    const auto latest = smg2::features::FindLatestAutosave(user_dir_);
    if (!latest)
      return 1;
    const auto parsed = detail::ParseAutosaveSlotNumber(detail::PathToUtf8(latest->filename()));
    if (!parsed || *parsed < 1 || *parsed > slots_)
      return 1;
    return (*parsed % slots_) + 1;
  }

  int DetermineInitialNativeBackupSlot(std::vector<std::uint8_t>& out_last_bytes) const {
    out_last_bytes.clear();
    const auto latest = smg2::features::FindLatestNativeBackup(user_dir_);
    if (!latest)
      return 1;
    detail::ReadFileBytes(*latest, out_last_bytes);
    const auto parsed =
        detail::ParseNativeBackupSlotNumber(detail::PathToUtf8(latest->filename()));
    if (!parsed || *parsed < 1 || *parsed > native_backup_slots_)
      return 1;
    return (*parsed % native_backup_slots_) + 1;
  }

  void RunLoop(std::stop_token stop_token) {
    using clock = std::chrono::steady_clock;

    const bool savestate_active = interval_seconds_ > 0;
    const int warmup_seconds =
        savestate_active ? ((interval_seconds_ < 60) ? std::min(interval_seconds_, 3) : 10) : 0;
    const auto warmup_duration = std::chrono::seconds(warmup_seconds);
    const auto interval_duration = std::chrono::seconds(interval_seconds_);
    const auto hotkey_cooldown = std::chrono::milliseconds(500);
    const auto native_poll_interval = std::chrono::milliseconds(250);

    int next_slot = DetermineInitialSlot();
    auto running_total = std::chrono::milliseconds::zero();
    auto since_last_save = std::chrono::milliseconds::zero();
    bool has_saved_once = false;
    auto last_tick = clock::now();
    auto last_hotkey_action = clock::now() - hotkey_cooldown;

    // Native Wii NAND save watcher state (GameData.bin -> SaveBackups/GameData_X.bin)
    const std::filesystem::path native_save_path = NativeSavePath(user_dir_, disc_id_);
    std::vector<std::uint8_t> last_backed_up_bytes;
    int next_native_slot =
        native_backup_enabled_ ? DetermineInitialNativeBackupSlot(last_backed_up_bytes) : 1;
    FileSnapshot last_native_snap =
        native_backup_enabled_ ? InspectFile(native_save_path) : FileSnapshot{};
    auto since_native_poll = std::chrono::milliseconds::zero();

    bool prev_f5 = false;
    bool prev_f9 = false;

    while (!stop_token.stop_requested()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      if (stop_token.stop_requested())
        break;

      const auto now = clock::now();
      auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_tick);
      last_tick = now;
      if (dt < std::chrono::milliseconds::zero())
        dt = std::chrono::milliseconds::zero();
      else if (dt > std::chrono::seconds(1))
        dt = std::chrono::seconds(1);

      auto& system = Core::System::GetInstance();
      const bool core_running = Core::GetState(system) == Core::State::Running;

      // 1. Primary: Native Wii NAND save auto-backup watcher (Hardcore Achievements safe)
      if (native_backup_enabled_ && core_running) {
        since_native_poll += dt;
        if (since_native_poll >= native_poll_interval) {
          since_native_poll = std::chrono::milliseconds::zero();
          const FileSnapshot current = InspectFile(native_save_path);
          const bool created_or_changed =
              current.exists && current.size > 0 &&
              (!last_native_snap.exists || current.size != last_native_snap.size ||
               current.mtime != last_native_snap.mtime);

          if (created_or_changed) {
            std::vector<std::uint8_t> bytes;
            if (detail::ReadFileBytes(native_save_path, bytes) && !bytes.empty()) {
              last_native_snap = current;
              if (bytes != last_backed_up_bytes) {
                const int slot = next_native_slot;
                const std::filesystem::path dest = NativeBackupSlotPath(user_dir_, slot);
                if (detail::WriteFileAtomic(dest, bytes)) {
                  last_backed_up_bytes = std::move(bytes);
                  std::cout << "autosave: backed up native Wii save -> "
                            << detail::PathToUtf8(dest) << '\n'
                            << std::flush;
                  OSD::AddMessage("Game saved (backup " + std::to_string(slot) + "/" +
                                      std::to_string(native_backup_slots_) + ")",
                                  OSD::Duration::SHORT, OSD::Color::GREEN);
                  next_native_slot = (next_native_slot % native_backup_slots_) + 1;
                }
              }
            }
          } else if (!current.exists) {
            last_native_snap = current;
          }
        }
      }

      // 2. Secondary (opt-in): Periodic Dolphin savestate autosave
      if (core_running && savestate_active) {
        running_total += dt;
        since_last_save += dt;

        const bool ready_for_save =
            (!has_saved_once && running_total >= warmup_duration &&
             since_last_save >= interval_duration) ||
            (has_saved_once && since_last_save >= interval_duration);

        if (ready_for_save && !stop_token.stop_requested() &&
            Core::GetState(system) == Core::State::Running) {
          const std::filesystem::path state_dir = user_dir_ / "StateSaves";
          std::error_code ec;
          std::filesystem::create_directories(state_dir, ec);
          if (!ec) {
            const int slot = next_slot;
            const std::filesystem::path target = AutosaveSlotPath(user_dir_, slot);
            State::SaveAs(system, detail::PathToUtf8(target));
            OSD::AddMessage("Autosaved (Slot " + std::to_string(slot) + "/" +
                                std::to_string(slots_) + ")",
                            OSD::Duration::SHORT, OSD::Color::GREEN);
            next_slot = (next_slot % slots_) + 1;
            has_saved_once = true;
            since_last_save = std::chrono::milliseconds::zero();
          }
        }
      }

      // 3. Quick-Save (F5) & Quick-Load (F9) hotkeys
#if defined(_WIN32)
      const bool f5_down = detail::IsKeyDown(VK_F5);
      const bool f9_down = detail::IsKeyDown(VK_F9);
      const bool active = core_running && detail::IsProcessWindowForeground();

      if (active && (now - last_hotkey_action) >= hotkey_cooldown &&
          !stop_token.stop_requested()) {
        if (f5_down && !prev_f5 && Core::GetState(system) == Core::State::Running) {
          const std::filesystem::path state_dir = user_dir_ / "StateSaves";
          std::error_code ec;
          std::filesystem::create_directories(state_dir, ec);
          if (!ec) {
            const std::filesystem::path target = QuicksavePath(user_dir_);
            State::SaveAs(system, detail::PathToUtf8(target));
            OSD::AddMessage("Quick Saved", OSD::Duration::SHORT, OSD::Color::GREEN);
            last_hotkey_action = now;
          }
        } else if (f9_down && !prev_f9 && Core::GetState(system) == Core::State::Running) {
          const std::filesystem::path target = QuicksavePath(user_dir_);
          std::error_code ec;
          if (std::filesystem::is_regular_file(target, ec) && !ec &&
              std::filesystem::file_size(target, ec) > 0 && !ec) {
            if (on_load_savestate_callback_)
              on_load_savestate_callback_();
            State::LoadAs(system, detail::PathToUtf8(target));
            OSD::AddMessage("Quick Loaded", OSD::Duration::SHORT, OSD::Color::CYAN);
          } else {
            OSD::AddMessage("No Quick Save found (press F5 to save)",
                            OSD::Duration::SHORT, OSD::Color::YELLOW);
          }
          last_hotkey_action = now;
        }
      }

      prev_f5 = f5_down;
      prev_f9 = f9_down;
#else
      (void)prev_f5;
      (void)prev_f9;
      (void)last_hotkey_action;
      (void)hotkey_cooldown;
#endif
    }
  }

  std::filesystem::path user_dir_;
  std::string disc_id_ = "SB4E01";
  int interval_seconds_ = 0;
  int slots_ = 3;
  LoadSavestateCallback on_load_savestate_callback_;
  bool native_backup_enabled_ = true;
  int native_backup_slots_ = 5;
  std::jthread thread_;
};

// Work around ModernGekko/DolphinNoGUI Windows teardown order:
// ~Runtime() calls UICommon::Shutdown() (destroying Config layers) before
// ~PlatformWin32() calls DestroyWindow(m_hwnd). If the render window still
// has focus, DestroyWindow sends WM_KILLFOCUS -> Config::SetCurrent() ->
// null deref (0xC0000005 -> 0xC000041D). Hide the DolphinNoGUI window and
// detach its WndProc to DefWindowProcW right after Runtime::Run() returns
// (while Config is still alive) so DestroyWindow cannot invoke WndProc
// after Config::Shutdown().
inline void DetachDolphinNoGuiWindowProc(bool headless) {
#if defined(_WIN32)
  if (headless)
    return;
  EnumThreadWindows(
      GetCurrentThreadId(),
      [](HWND hwnd, LPARAM) -> BOOL {
        wchar_t cls[64]{};
        const int len = GetClassNameW(hwnd, cls, 64);
        if (len > 0 && std::wstring_view(cls, static_cast<std::size_t>(len)) == L"DolphinNoGUI") {
          ShowWindow(hwnd, SW_HIDE);
          SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                            reinterpret_cast<LONG_PTR>(&DefWindowProcW));
        }
        return TRUE;
      },
      0);
#else
  (void)headless;
#endif
}

}  // namespace smg2::features
