#pragma once

// Super Mario Galaxy 2 (SB4E01) Wii Remote + Nunchuk & Co-Star Luma control profiles.
//
// Supports four presets selectable via CLI (--controls <preset>), config.ini,
// or RecompLauncher settings:
//   - auto          : Detects SDL3 gamepad; picks gamepad-gyro if IMU gyro is
//                     available (DualSense / DualShock 4 / Switch Pro), else
//                     gamepad-stick (3D All-Stars style), else kbm (WASD+Mouse).
//   - gamepad-stick : Hybrid 3D All-Stars gamepad (Left Stick move, A jump,
//                     X/Y spin shake, B/RT Star Bit/Yoshi, LT crouch Z, LB/R3
//                     camera C, Right Stick + Mouse IR pointer, Left Stick tilt
//                     for Fluzzard/Star Ball). Falls back to kbm if no gamepad.
//   - gamepad-gyro  : Native IMU Gyroscope IR pointer + physical Tilt (DualSense,
//                     DualShock 4, Switch Pro) with R3/RB Recenter and Right Stick
//                     secondary pointer nudge. Falls back to kbm if no gamepad.
//   - kbm           : Keyboard + Mouse (WASD move & tilt, Mouse 1:1 IR pointer,
//                     Space Jump, LMB/F/Q Spin, RMB Star Bit/Yoshi, Shift Crouch,
//                     E/MMB Center Camera, Arrows D-Pad).
//
// Player 2 (Co-Star Luma) is enabled by default on [Wiimote2] (Source = 1,
// Extension = None): binds to a 2nd SDL3 gamepad when connected, or Mouse+Click
// when P1 is on a single gamepad (on Windows).

#include <SDL3/SDL.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace smg2::controls {

inline constexpr const char* kKeyboardDevice = "DInput/0/Keyboard Mouse";
inline constexpr const char* kProfileMarker = "# SMG2Recomp Control Profile v1";

enum class Preset {
  Auto,
  GamepadStick,
  GamepadGyro,
  KeyboardMouse,
};

struct DetectedGamepad {
  std::string device;
  std::string label;
  bool has_gyro = false;
  bool has_accel = false;
};

inline std::string LowerAscii(std::string s) {
  std::ranges::transform(s, s.begin(),
                         [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

inline std::optional<Preset> ParsePreset(std::string_view value) {
  const std::string lower = LowerAscii(std::string(value));
  if (lower.empty() || lower == "auto")
    return Preset::Auto;
  if (lower == "gamepad-stick" || lower == "stick" || lower == "hybrid" || lower == "gamepad")
    return Preset::GamepadStick;
  if (lower == "gamepad-gyro" || lower == "gyro" || lower == "motion")
    return Preset::GamepadGyro;
  if (lower == "kbm" || lower == "keyboard" || lower == "mouse" || lower == "keyboard-mouse")
    return Preset::KeyboardMouse;
  return std::nullopt;
}

inline std::string PresetName(Preset preset) {
  switch (preset) {
    case Preset::Auto:
      return "auto";
    case Preset::GamepadStick:
      return "gamepad-stick";
    case Preset::GamepadGyro:
      return "gamepad-gyro";
    case Preset::KeyboardMouse:
      return "kbm";
  }
  return "auto";
}

// Enumerate connected SDL3 gamepads while SDL is already initialized (e.g. lobby).
inline std::vector<DetectedGamepad> EnumerateGamepadsActiveSdl() {
  std::vector<DetectedGamepad> pads;
  std::unordered_map<std::string, int> counts;
  int count = 0;
  if (SDL_JoystickID* ids = SDL_GetJoysticks(&count)) {
    for (int i = 0; i < count && pads.size() < 4; ++i) {
      if (!SDL_IsGamepad(ids[i]))
        continue;
      const char* raw = SDL_GetGamepadNameForID(ids[i]);
      const std::string name = (raw && *raw) ? raw : "Unknown Controller";
      const int dev_id = counts[name]++;
      bool has_gyro = false;
      bool has_accel = false;
      if (SDL_Gamepad* gp = SDL_OpenGamepad(ids[i])) {
        has_gyro = SDL_GamepadHasSensor(gp, SDL_SENSOR_GYRO);
        has_accel = SDL_GamepadHasSensor(gp, SDL_SENSOR_ACCEL);
        SDL_CloseGamepad(gp);
      }
      DetectedGamepad item;
      item.device = "SDL/" + std::to_string(dev_id) + "/" + name;
      item.label = dev_id == 0 ? name : (name + " (" + std::to_string(dev_id + 1) + ")");
      if (has_gyro)
        item.label += " [Gyro]";
      item.has_gyro = has_gyro;
      item.has_accel = has_accel;
      pads.push_back(std::move(item));
    }
    SDL_free(ids);
  }
  return pads;
}

// Standalone SDL probe (ONLY call when Dolphin is NOT running and before/outside Vulkan).
// Uses SDL_InitSubSystem / SDL_QuitSubSystem (never SDL_Quit) and disables SDL's WGI
// backend on Windows (matching Dolphin's InputBackend) so first-run probing cannot
// corrupt Win32/COM/SDL global state and trigger 0xC000041D on Windows Vulkan teardown.
inline std::vector<DetectedGamepad> ProbeConnectedGamepads() {
  std::vector<DetectedGamepad> pads;
#if defined(_WIN32)
  SDL_SetHint(SDL_HINT_JOYSTICK_WGI, "0");
#endif
  constexpr SDL_InitFlags kProbeFlags = SDL_INIT_GAMEPAD | SDL_INIT_JOYSTICK;
  if (!SDL_InitSubSystem(kProbeFlags))
    return pads;
  pads = EnumerateGamepadsActiveSdl();
  SDL_QuitSubSystem(kProbeFlags);
  return pads;
}

inline Preset ResolveEffectivePreset(Preset requested, const DetectedGamepad* primary_pad) {
  if (requested == Preset::KeyboardMouse)
    return Preset::KeyboardMouse;
  if (!primary_pad)
    return Preset::KeyboardMouse;
  if (requested == Preset::Auto)
    return primary_pad->has_gyro ? Preset::GamepadGyro : Preset::GamepadStick;
  return requested;
}

inline void WritePlayer1KbmSection(std::ostream& out) {
  out << "Source = 1\n"
      << "Device = " << kKeyboardDevice << '\n'
      << "Buttons/A = SPACE\n"
         "Buttons/B = `Click 1`\n"
         "Buttons/1 = `1`\n"
         "Buttons/2 = `2`\n"
         "Buttons/- = TAB\n"
         "Buttons/+ = RETURN | ESCAPE\n"
         "Buttons/Home = HOME\n"
         "D-Pad/Up = UP\n"
         "D-Pad/Down = DOWN\n"
         "D-Pad/Left = LEFT\n"
         "D-Pad/Right = RIGHT\n"
         "IR/Up = `Cursor Y-`\n"
         "IR/Down = `Cursor Y+`\n"
         "IR/Left = `Cursor X-`\n"
         "IR/Right = `Cursor X+`\n"
         "IR/Total Yaw = 30.\n"
         "IR/Total Pitch = 24.\n"
         "IR/Vertical Offset = 0.\n"
         "IR/Relative Input = False\n"
         "IR/Auto-Hide = False\n"
         "Shake/X = `Click 0` | F | Q\n"
         "Shake/Y = `Click 0` | F | Q\n"
         "Shake/Z = `Click 0` | F | Q\n"
         "Tilt/Forward = W | UP\n"
         "Tilt/Backward = S | DOWN\n"
         "Tilt/Left = A | LEFT\n"
         "Tilt/Right = D | RIGHT\n"
         "Tilt/Angle = 65.\n"
         "IMUIR/Enabled = False\n"
         "Extension = Nunchuk\n"
         "Nunchuk/Buttons/C = E | `Click 2`\n"
         "Nunchuk/Buttons/Z = LSHIFT | LCONTROL\n"
         "Nunchuk/Stick/Up = W\n"
         "Nunchuk/Stick/Down = S\n"
         "Nunchuk/Stick/Left = A\n"
         "Nunchuk/Stick/Right = D\n"
         "Nunchuk/Stick/Calibration = 100.00\n"
         "Nunchuk/Shake/X = `Click 0` | F | Q\n"
         "Nunchuk/Shake/Y = `Click 0` | F | Q\n"
         "Nunchuk/Shake/Z = `Click 0` | F | Q\n"
         "Options/Sideways Wiimote = False\n";
}

inline void WritePlayer1GamepadStickSection(std::ostream& out, const std::string& device) {
  out << "Source = 1\n"
      << "Device = " << device << '\n'
      << "Buttons/A = `Button S`\n"
         "Buttons/B = `Trigger R` | `Button E`\n"
         "Buttons/1 = `Back`\n"
         "Buttons/2 = `Thumb L`\n"
         "Buttons/- = `Back`\n"
         "Buttons/+ = `Start`\n"
         "Buttons/Home = `Guide`\n"
         "D-Pad/Up = `Pad N`\n"
         "D-Pad/Down = `Pad S`\n"
         "D-Pad/Left = `Pad W`\n"
         "D-Pad/Right = `Pad E`\n";
#if defined(_WIN32)
  // Hybrid: Right Stick controls the Star Bit cursor smoothly, while Mouse also
  // works seamlessly anytime if you reach for it.
  out << "IR/Up = `Right Y+` | `DInput/0/Keyboard Mouse:Cursor Y-`\n"
         "IR/Down = `Right Y-` | `DInput/0/Keyboard Mouse:Cursor Y+`\n"
         "IR/Left = `Right X-` | `DInput/0/Keyboard Mouse:Cursor X-`\n"
         "IR/Right = `Right X+` | `DInput/0/Keyboard Mouse:Cursor X+`\n";
#else
  out << "IR/Up = `Right Y+`\n"
         "IR/Down = `Right Y-`\n"
         "IR/Left = `Right X-`\n"
         "IR/Right = `Right X+`\n";
#endif
  out << "IR/Recenter = `Thumb R` | `Shoulder R`\n"
         "IR/Total Yaw = 30.\n"
         "IR/Total Pitch = 24.\n"
         "IR/Vertical Offset = 0.\n"
         "IR/Relative Input = True\n"
         "IR/Auto-Hide = False\n"
         "Shake/X = `Button W` | `Button N`\n"
         "Shake/Y = `Button W` | `Button N`\n"
         "Shake/Z = `Button W` | `Button N`\n"
         "Tilt/Forward = `Left Y+`\n"
         "Tilt/Backward = `Left Y-`\n"
         "Tilt/Left = `Left X-`\n"
         "Tilt/Right = `Left X+`\n"
         "Tilt/Angle = 65.\n"
         "IMUIR/Enabled = False\n"
         "Rumble/Motor = `Motor L` | `Motor R`\n"
         "Extension = Nunchuk\n"
         "Nunchuk/Buttons/C = `Shoulder L` | `Thumb R`\n"
         "Nunchuk/Buttons/Z = `Trigger L`\n"
         "Nunchuk/Stick/Up = `Left Y+`\n"
         "Nunchuk/Stick/Down = `Left Y-`\n"
         "Nunchuk/Stick/Left = `Left X-`\n"
         "Nunchuk/Stick/Right = `Left X+`\n"
         "Nunchuk/Stick/Calibration = 100.00\n"
         "Nunchuk/Shake/X = `Button W` | `Button N`\n"
         "Nunchuk/Shake/Y = `Button W` | `Button N`\n"
         "Nunchuk/Shake/Z = `Button W` | `Button N`\n"
         "Options/Sideways Wiimote = False\n";
}

inline void WritePlayer1GamepadGyroSection(std::ostream& out, const std::string& device) {
  out << "Source = 1\n"
      << "Device = " << device << '\n'
      << "Buttons/A = `Button S`\n"
         "Buttons/B = `Trigger R` | `Button E`\n"
         "Buttons/1 = `Back`\n"
         "Buttons/2 = `Thumb L`\n"
         "Buttons/- = `Back`\n"
         "Buttons/+ = `Start`\n"
         "Buttons/Home = `Guide`\n"
         "D-Pad/Up = `Pad N`\n"
         "D-Pad/Down = `Pad S`\n"
         "D-Pad/Left = `Pad W`\n"
         "D-Pad/Right = `Pad E`\n"
         "IR/Up = `Right Y+`\n"
         "IR/Down = `Right Y-`\n"
         "IR/Left = `Right X-`\n"
         "IR/Right = `Right X+`\n"
         "IR/Recenter = `Thumb R` | `Shoulder R`\n"
         "IR/Total Yaw = 30.\n"
         "IR/Total Pitch = 24.\n"
         "IR/Vertical Offset = 0.\n"
         "IR/Relative Input = True\n"
         "IR/Auto-Hide = False\n"
         "Shake/X = `Button W` | `Button N`\n"
         "Shake/Y = `Button W` | `Button N`\n"
         "Shake/Z = `Button W` | `Button N`\n"
         "IMUAccelerometer/Up = `Accel Up`\n"
         "IMUAccelerometer/Down = `Accel Down`\n"
         "IMUAccelerometer/Left = `Accel Left`\n"
         "IMUAccelerometer/Right = `Accel Right`\n"
         "IMUAccelerometer/Forward = `Accel Forward`\n"
         "IMUAccelerometer/Backward = `Accel Backward`\n"
         "IMUGyroscope/Dead Zone = 2.\n"
         "IMUGyroscope/Pitch Up = `Gyro Pitch Up`\n"
         "IMUGyroscope/Pitch Down = `Gyro Pitch Down`\n"
         "IMUGyroscope/Roll Left = `Gyro Roll Left`\n"
         "IMUGyroscope/Roll Right = `Gyro Roll Right`\n"
         "IMUGyroscope/Yaw Left = `Gyro Yaw Left`\n"
         "IMUGyroscope/Yaw Right = `Gyro Yaw Right`\n"
         "IMUIR/Enabled = True\n"
         "IMUIR/Recenter = `Thumb R` | `Shoulder R`\n"
         "IMUIR/Total Yaw = 28.\n"
         "IMUIR/Accelerometer Influence = 2.\n"
         "Rumble/Motor = `Motor L` | `Motor R`\n"
         "Extension = Nunchuk\n"
         "Nunchuk/Buttons/C = `Shoulder L`\n"
         "Nunchuk/Buttons/Z = `Trigger L`\n"
         "Nunchuk/Stick/Up = `Left Y+`\n"
         "Nunchuk/Stick/Down = `Left Y-`\n"
         "Nunchuk/Stick/Left = `Left X-`\n"
         "Nunchuk/Stick/Right = `Left X+`\n"
         "Nunchuk/Stick/Calibration = 100.00\n"
         "Nunchuk/Shake/X = `Button W` | `Button N`\n"
         "Nunchuk/Shake/Y = `Button W` | `Button N`\n"
         "Nunchuk/Shake/Z = `Button W` | `Button N`\n"
         "Options/Sideways Wiimote = False\n";
}

inline void WriteCoStarLumaSection(std::ostream& out, const std::string& device, bool use_gyro) {
  out << "Source = 1\n"
      << "Device = " << device << '\n';
  if (device == kKeyboardDevice) {
    // Co-Star Luma on Mouse + Keyboard (lets a 2nd player jump in with the mouse
    // alongside P1 on a gamepad!).
    out << "Buttons/A = `Click 0`\n"
           "Buttons/B = `Click 1`\n"
           "Buttons/1 = `1`\n"
           "Buttons/2 = `2`\n"
           "Buttons/- = BACK\n"
           "Buttons/+ = RETURN\n"
           "D-Pad/Up = UP\n"
           "D-Pad/Down = DOWN\n"
           "D-Pad/Left = LEFT\n"
           "D-Pad/Right = RIGHT\n"
           "IR/Up = `Cursor Y-`\n"
           "IR/Down = `Cursor Y+`\n"
           "IR/Left = `Cursor X-`\n"
           "IR/Right = `Cursor X+`\n"
           "IR/Total Yaw = 30.\n"
           "IR/Total Pitch = 24.\n"
           "IR/Vertical Offset = 0.\n"
           "IR/Relative Input = False\n"
           "Shake/X = SPACE | `Click 2`\n"
           "Shake/Y = SPACE | `Click 2`\n"
           "Shake/Z = SPACE | `Click 2`\n"
           "IMUIR/Enabled = False\n"
           "Extension = None\n"
           "Options/Sideways Wiimote = False\n";
  } else {
    out << "Buttons/A = `Button S`\n"
           "Buttons/B = `Trigger R` | `Button E`\n"
           "Buttons/1 = `Back`\n"
           "Buttons/2 = `Thumb L`\n"
           "Buttons/- = `Back`\n"
           "Buttons/+ = `Start`\n"
           "Buttons/Home = `Guide`\n"
           "D-Pad/Up = `Pad N`\n"
           "D-Pad/Down = `Pad S`\n"
           "D-Pad/Left = `Pad W`\n"
           "D-Pad/Right = `Pad E`\n"
           "IR/Up = `Left Y+` | `Right Y+`\n"
           "IR/Down = `Left Y-` | `Right Y-`\n"
           "IR/Left = `Left X-` | `Right X-`\n"
           "IR/Right = `Left X+` | `Right X+`\n"
           "IR/Recenter = `Thumb R` | `Shoulder R`\n"
           "IR/Total Yaw = 30.\n"
           "IR/Total Pitch = 24.\n"
           "IR/Vertical Offset = 0.\n"
           "IR/Relative Input = True\n"
           "Shake/X = `Button W` | `Button N`\n"
           "Shake/Y = `Button W` | `Button N`\n"
           "Shake/Z = `Button W` | `Button N`\n";
    if (use_gyro) {
      out << "IMUAccelerometer/Up = `Accel Up`\n"
             "IMUAccelerometer/Down = `Accel Down`\n"
             "IMUAccelerometer/Left = `Accel Left`\n"
             "IMUAccelerometer/Right = `Accel Right`\n"
             "IMUAccelerometer/Forward = `Accel Forward`\n"
             "IMUAccelerometer/Backward = `Accel Backward`\n"
             "IMUGyroscope/Dead Zone = 2.\n"
             "IMUGyroscope/Pitch Up = `Gyro Pitch Up`\n"
             "IMUGyroscope/Pitch Down = `Gyro Pitch Down`\n"
             "IMUGyroscope/Roll Left = `Gyro Roll Left`\n"
             "IMUGyroscope/Roll Right = `Gyro Roll Right`\n"
             "IMUGyroscope/Yaw Left = `Gyro Yaw Left`\n"
             "IMUGyroscope/Yaw Right = `Gyro Yaw Right`\n"
             "IMUIR/Enabled = True\n"
             "IMUIR/Recenter = `Thumb R` | `Shoulder R`\n";
    } else {
      out << "IMUIR/Enabled = False\n";
    }
    out << "Rumble/Motor = `Motor L` | `Motor R`\n"
           "Extension = None\n"
           "Options/Sideways Wiimote = False\n";
  }
}

struct WriteResult {
  bool ok = false;
  Preset effective_preset = Preset::KeyboardMouse;
  std::string p1_device;
  std::string p2_device;
  std::string error;
};

// Write WiimoteNew.ini for Super Mario Galaxy 2 (P1 Mario + optional P2 Co-Star Luma).
inline WriteResult WriteWiimoteConfig(const std::filesystem::path& user_directory,
                                      Preset requested_preset,
                                      std::span<const DetectedGamepad> gamepads,
                                      bool enable_p2_costar) {
  WriteResult result;
  const std::filesystem::path dest = user_directory / "Config" / "WiimoteNew.ini";
  std::error_code ec;
  std::filesystem::create_directories(dest.parent_path(), ec);
  if (ec) {
    result.error = "cannot create Config directory: " + ec.message();
    return result;
  }

  const DetectedGamepad* p1_pad = gamepads.empty() ? nullptr : &gamepads[0];
  const Preset effective = ResolveEffectivePreset(requested_preset, p1_pad);
  result.effective_preset = effective;

  std::ofstream out(dest, std::ios::trunc);
  if (!out) {
    result.error = "cannot write " + dest.string();
    return result;
  }

  out << kProfileMarker << " (preset=" << PresetName(effective)
      << ", requested=" << PresetName(requested_preset)
      << ", costar=" << (enable_p2_costar ? "on" : "off") << ")\n";

  // Player 1: Mario (Wii Remote + Nunchuk)
  out << "[Wiimote1]\n";
  if (effective == Preset::KeyboardMouse || !p1_pad) {
    result.p1_device = kKeyboardDevice;
    WritePlayer1KbmSection(out);
  } else if (effective == Preset::GamepadGyro) {
    result.p1_device = p1_pad->device;
    WritePlayer1GamepadGyroSection(out, p1_pad->device);
  } else {
    result.p1_device = p1_pad->device;
    WritePlayer1GamepadStickSection(out, p1_pad->device);
  }

  // Player 2: Co-Star Luma (Wii Remote, no Nunchuk required)
  out << "[Wiimote2]\n";
  if (enable_p2_costar) {
    if (gamepads.size() >= 2) {
      result.p2_device = gamepads[1].device;
      const bool p2_gyro =
          (requested_preset == Preset::GamepadGyro) ||
          (requested_preset == Preset::Auto && gamepads[1].has_gyro);
      WriteCoStarLumaSection(out, gamepads[1].device, p2_gyro);
    } else if (effective != Preset::KeyboardMouse) {
#if defined(_WIN32)
      // P1 is on gamepad, so P2 Co-Star Luma gets the Mouse automatically!
      result.p2_device = kKeyboardDevice;
      WriteCoStarLumaSection(out, kKeyboardDevice, false);
#else
      out << "Source = 0\n";
#endif
    } else {
      // P1 is using Keyboard+Mouse and no 2nd controller is plugged in: keep
      // Wiimote2 connected only when a second device exists so P1 mouse clicks
      // don't double-trigger Co-Star Luma.
      out << "Source = 0\n";
    }
  } else {
    out << "Source = 0\n";
  }

  out << "[Wiimote3]\nSource = 0\n"
         "[Wiimote4]\nSource = 0\n"
         "[BalanceBoard]\nSource = 0\n";

  if (!out) {
    result.error = "failed writing " + dest.string();
    return result;
  }
  result.ok = true;
  return result;
}

// Write WiimoteNew.ini from explicit Netplay controller device list (1-2 local remotes).
inline bool WriteNetplayWiimoteConfig(const std::filesystem::path& user_directory,
                                      Preset requested_preset,
                                      std::span<const std::string> devices,
                                      std::string* error) {
  if (devices.empty() || devices.size() > 2) {
    if (error)
      *error = "select 1 or 2 local controllers for Super Mario Galaxy 2 Netplay";
    return false;
  }
  const std::filesystem::path dest = user_directory / "Config" / "WiimoteNew.ini";
  std::error_code ec;
  std::filesystem::create_directories(dest.parent_path(), ec);
  if (ec) {
    if (error)
      *error = "cannot create Config directory: " + ec.message();
    return false;
  }
  std::ofstream out(dest, std::ios::trunc);
  if (!out) {
    if (error)
      *error = "cannot write " + dest.string();
    return false;
  }
  out << kProfileMarker << " (netplay, preset=" << PresetName(requested_preset) << ")\n";
  for (std::size_t i = 0; i < 4; ++i) {
    out << "[Wiimote" << (i + 1) << "]\n";
    if (i >= devices.size()) {
      out << "Source = 0\n";
      continue;
    }
    const std::string& dev = devices[i];
    if (i == 0) {
      if (dev == kKeyboardDevice || requested_preset == Preset::KeyboardMouse)
        WritePlayer1KbmSection(out);
      else if (requested_preset == Preset::GamepadGyro)
        WritePlayer1GamepadGyroSection(out, dev);
      else
        WritePlayer1GamepadStickSection(out, dev);
    } else {
      WriteCoStarLumaSection(out, dev, requested_preset == Preset::GamepadGyro);
    }
  }
  out << "[BalanceBoard]\nSource = 0\n";
  return static_cast<bool>(out);
}

// Read the requested preset & costar mode from an existing WiimoteNew.ini header comment.
inline bool HasCurrentSmg2Profile(const std::filesystem::path& user_directory,
                                  std::optional<Preset> required_preset,
                                  std::optional<bool> required_costar) {
  const std::filesystem::path ini = user_directory / "Config" / "WiimoteNew.ini";
  std::ifstream in(ini);
  if (!in)
    return false;
  std::string first_line;
  std::getline(in, first_line);
  if (first_line.find(kProfileMarker) == std::string::npos)
    return false;
  if (required_preset) {
    const std::string needle = "requested=" + PresetName(*required_preset);
    if (first_line.find(needle) == std::string::npos)
      return false;
  }
  if (required_costar) {
    const std::string needle = std::string("costar=") + (*required_costar ? "on" : "off");
    if (first_line.find(needle) == std::string::npos)
      return false;
  }
  return true;
}

}  // namespace smg2::controls
