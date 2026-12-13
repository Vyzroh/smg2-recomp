# Super Mario Galaxy 2 Recompiled (`SB4E01` / `SB4P01` / `SB4J01`)

A static recompilation project that builds a native PC port of **Super Mario Galaxy 2** (**USA `SB4E01`**, **Europe `SB4P01`**, and **Japan `SB4J01`**, Rev 0) using [DolRecomp](https://github.com/ExpansionPak/DolRecomp) and [ModernGekko](https://github.com/ExpansionPak/ModernGekko).

> **Legal / No Game Files Notice**
> This repository contains **zero Nintendo game files, disc images, executables, assets, or generated game code**. You must supply your own legally dumped copy of *Super Mario Galaxy 2* (USA `SB4E01`, Europe `SB4P01`, or Japan `SB4J01`, `.iso`, `.rvz`, `.wbfs`, `.gcz`, `.wia`, or extracted folder). All extraction and static recompilation happen locally on your machine.

## How It Works

1. `SMG2RecompPrepare` (native C++ using Dolphin's `DiscIO`) decrypts and extracts your local *Super Mario Galaxy 2* Wii disc (`.iso`, `.rvz`, `.wbfs`, `.gcz`, `.wia`) into `work/game/` (`sys/` + `files/`, gitignored).
2. `tools/find_idle_loops.py` locates your disc's `OSThread::SelectThread` idle spin loop (`0x805BCCB0` on USA/Europe/Japan Rev 0) and configures `StaticRecompIdlePC` in `<DISC_ID>.ini` so the game idles cleanly without pegging CPU cores at 60 Hz.
3. **DolRecomp** translates all PowerPC Broadway instructions in `sys/main.dol` (e.g. `1,637,736` instructions on `SB4E01`) into split C chunks (`0` unknown instructions).
4. **Clang (`-O3` + ThinLTO)** compiles the generated C into a native shared library (`g<DISC_ID>_recomp.dll` / `.so` / `.dylib`). Note: Unlike many Wii titles, Super Mario Galaxy 2 has **zero `.rel` overlays** (`0` `.rel` files across USA, Europe, and Japan; **100% of game code lives in `main.dol`** and runs natively!).
5. **ModernGekko** (RecompCore / Dolphin-derived runtime) loads `gSB4E01_recomp`, runs `main.dol` natively, and provides Vulkan/OpenGL/D3D11 graphics, Cubeb audio, SDL3 gamepad support, save states, native motion controls, and netplay.

## Prerequisites

### Windows (Primary / Tested)
- **Git**
- **Python 3.10+**
- **Visual Studio 2022** (or Build Tools) with the **Desktop development with C++** workload (MSVC x64 + Windows SDK)
- **CMake**, **Ninja**, and **LLVM/Clang** (recommended for full performance compilation)
  - Quick install via [Scoop](https://scoop.sh):
    ```powershell
    scoop install cmake ninja llvm
    ```
- Your own dumped **Super Mario Galaxy 2 (USA / Europe / Japan)** Wii disc image (`.iso`, `.rvz`, `.wbfs`, `.gcz`, `.wia`) or extracted folder.

### Linux / macOS
- **CMake**, **Ninja**, **Clang**, **Python 3.10+**, and the platform dependencies documented in [ModernGekko-Template](https://github.com/ExpansionPak/ModernGekko-Template#dependencies).

## Quick Start

1. Clone this repository with submodules:
   ```bash
   git clone --recurse-submodules https://github.com/Vyzroh/smg2-recomp.git
   cd smg2-recomp
   ```
   *(If you cloned without `--recurse-submodules`, `setup.py` will initialize them automatically.)*

2. Run the one-command setup with your own Super Mario Galaxy 2 disc image (USA, Europe, or Japan):
   ```bash
   python setup.py --disc "path/to/Super Mario Galaxy 2.iso"
   ```
   This builds the runtime and recompiler, extracts your disc locally into `work/game/`, recompiles `main.dol` into `g<DISC_ID>_recomp.dll` (or `.so` / `.dylib`), and stages a self-contained portable folder in `dist/SMG2Recomp/`.

3. Play:
   ```bash
   python play.py           # Opens the SMG2Recomp GUI launcher (settings, controls, Netplay, Play)
   python play.py --direct  # Boots directly into local play
   ```

## Control Presets & Options

SMG2 Recompiled supports flexible control schemes via `--controls <preset>` or the RecompLauncher Controls settings:

1. **`auto` (default):** Automatically detects connected SDL3 gamepads; uses `gamepad-gyro` if a controller with a hardware IMU gyro is detected (DualSense / DualShock 4 / Switch Pro), otherwise falls back to `gamepad-stick`, or `kbm` on keyboard-only systems.
2. **`gamepad-stick` (Hybrid 3D All-Stars Style):**
   - **Left Stick:** Nunchuk move & Fluzzard / Star Ball tilt
   - **A (`Button S`):** Jump
   - **X / Y:** Spin Attack (Shake)
   - **B / RT:** Shoot Star Bit / Yoshi Tongue / Pull Star
   - **LT:** Z Crouch / Ground Pound / Long Jump
   - **LB / R3:** C Center Camera
   - **Right Stick (+ Mouse fallback on Windows):** IR Pointer
   - **D-Pad:** Camera control
   - **Start (`+`), Back (`-`):** Pause / Map menus
3. **`gamepad-gyro` (Native Motion Gyroscope):**
   - Same face/stick bindings as `gamepad-stick`
   - **Native SDL3 IMU Gyroscope & Accelerometer:** True physical pointer aiming and tilt controls for Fluzzard / Star Ball sections (DualSense, DualShock 4, Switch Pro Controller)
   - **R3 / RB:** Recenter pointer
   - **Right Stick:** Secondary pointer nudge / calibration assist
4. **`kbm` (Keyboard + Mouse):**
   - **WASD:** Move & Tilt
   - **Mouse:** 1:1 IR Pointer
   - **Space:** Jump (A)
   - **LMB / F / Q:** Spin Attack (Shake)
   - **RMB:** Star Bit / Yoshi Tongue (B)
   - **Shift / Ctrl:** Crouch / Ground Pound (Z)
   - **E / MMB:** Center Camera (C)
   - **Arrows:** D-Pad
   - **Enter / Esc (`+`), Tab (`-`):** Menus

## Audio Volume & Autosave

### Volume Adjuster
- **RecompLauncher:** Use the **Audio → Master Volume (%)** slider (`0–100%`, step `5`, saved to `smg2.ini` under `[Audio] volume`).
- **CLI:** Pass `--volume <0-100>` to override the saved volume for a single launch (or `--mute` to start muted).
- **In-Game Hotkeys:**
  - `Ctrl + Up` / `Ctrl + =` / `Ctrl + Numpad+`: Volume `+5%` (unmutes if muted)
  - `Ctrl + Down` / `Ctrl + -` / `Ctrl + Numpad-`: Volume `-5%`
  - `Ctrl + M`: Toggle Mute (remembers last non-zero volume)
  - In-game adjustments show an OSD toast and persist to `smg2.ini`.

### Autosave & Quick-Save
- **Built-in Wii NAND Saving + Automatic Backups (Default):**
  - Super Mario Galaxy 2 automatically saves to Wii NAND (`Wii/title/00010000/<title-id-hex>/data/GameData.bin`, where `<title-id-hex>` is `53423445` for USA, `53423450` for Europe, or `5342344a` for Japan) after collecting Power Stars, Grand Stars, and major milestones (or via Pause → Save & Quit on Starship Mario).
  - By default (`[Autosave] native_backup_enabled = true`, `native_backup_slots = 5` in `smg2.ini`), the runner watches `GameData.bin` and automatically creates rolling backups (`SaveBackups/GameData_1.bin..GameData_5.bin`) whenever the game saves, showing an OSD toast.
  - Native Wii NAND saves and backups **preserve Hardcore Recomp Achievements**.
- **Optional Savestate Autosave & Quick-Save:**
  - Configured under **Saves** in RecompLauncher (`smg2.ini` `[Autosave]`):
    - **Native Wii Save Backups:** `Enabled — 5 Rolling Backups (Default)` or `Disabled`
    - **Savestate Autosave (Optional Mid-Level Checkpoints):** `Off — Use Built-in Game Saving (Default)`, `Every 2 min`, `Every 5 min`, `Every 10 min`, or `Every 15 min`
    - **Autosave Rolling Slots** *(Advanced)*: `1`, `3 (Default)`, `5`, or `10` rolling `StateSaves/autosave_N.sav` files
    - **Resume on Start** *(Advanced)*: `Off (Title Screen)` or `On (Resume Latest Autosave — Casual Mode)`
  - Use **Open Save Backups Folder** or **Open Save States Folder** in RecompLauncher actions to access `SaveBackups/` and `StateSaves/`.
- **CLI:**
  - `--autosave <minutes>` (`0` disables periodic savestate autosave; `1–60` enables/overrides interval)
  - `--autosave-seconds <seconds>` (custom savestate interval in seconds)
  - `--autosave-slots <1-10>` (overrides rolling savestate slot count)
  - `--resume-autosave` (loads newest `StateSaves/autosave_*.sav` on startup)
  - `--no-autosave` (disables both periodic savestate autosave and native save backup watcher for the launch)
- **In-Game Hotkeys:**
  - `F5`: Quick-Save to `StateSaves/quicksave.sav`
  - `F9`: Quick-Load from `StateSaves/quicksave.sav`
- **Achievements Note:** Built-in Wii NAND saving, automatic `SaveBackups/GameData_*.bin` snapshots, and pressing `F5` do **not** affect Hardcore achievements. Loading any savestate (`--resume-autosave`, `Autosave/resume_on_start=true`, or `F9` quick-load) switches RecompAchievements into **Casual Mode** for that session.

## Display, Widescreen, 4K–8K & 60 Hz Pacing

- **Resolution (`1x` Native up to `12x` 8K):** Choose `640x528`, `1280x720`, `1920x1080`, `2560x1440`, `4K (3840x2160)`, `5K (5120x2880)`, or `8K (7680x4320)` in RecompLauncher (`config.ini`).
- **Aspect Ratio & Widescreen (`--aspect`):** Supports native `auto` (`16:9`), `16:9`, `4:3`, `21:9` Ultrawide, `32:9` Super Ultrawide (via Dolphin's Widescreen Hack + custom aspect ratio), and `stretch` (`smg2.ini` `[Display] aspect_ratio`).
- **VSync, Anisotropic Filtering, MSAA & FPS Overlay:** Configurable in RecompLauncher (**Display**) or via `--vsync`/`--no-vsync`, `--anisotropy <1|2|4|8|16>`, `--msaa <1|2|4|8>`, and `--show-fps`/`--no-show-fps`.
- **Rock-Solid 59.94 Hz Physics Pacing:** Super Mario Galaxy 2's game logic, gravity, and animations run at a fixed 60 Hz tick (`1 tick = 1 frame`). The runner and `SB4E01.ini` / `SB4P01.ini` / `SB4J01.ini` lock `EmulationSpeed = 1.0`, `PrecisionFrameTiming = True`, `SyncOnSkipIdle = True`, `FastDiscSpeed = False`, `ImmediateXFBEnable = False`, and `AudioPreservePitch = True` so gameplay and music never speed up or micro-stutter.

## Multiplayer & Co-Star Mode

### Local 2-Player Co-Star Luma
- Enabled by default (`[Wiimote2]` active via `--co-star`). Toggle off with `--single-player`.
- Player 2 uses a 2nd connected SDL3 gamepad, or Mouse+Click when Player 1 is using a gamepad on Windows. Player 2 can collect Star Bits, freeze enemies, stun hazards, and jump on platforms.

### Online Co-Star Netplay (Direct-IP UDP)
Play co-op online with friends over UDP lockstep Netplay with automatic save sync and adaptive input buffering:
- **Via GUI Launcher:** Run `python play.py` (or `SMG2Recomp.exe`) → click **Host Netplay** or **Join Netplay**.
- **Via CLI:**
  ```bash
  # Open the in-runner Online Co-Star Host / Join dialog
  python play.py --netplay

  # Host a session directly on UDP port 2626 (forward UDP 2626 or use LAN / Tailscale / ZeroTier)
  python play.py --host --port 2626 --name Mario

  # Join a host session directly
  python play.py --join <host-ip> --port 2626 --name Luma
  ```

## Recomp Achievements & Portable SDK

- **Recomp Achievements:** Built-in Wii MEM1 + MEM2 live RAM reader polling at 60 Hz for RecompLauncher achievements, Beaten/Mastered tracking, and leaderboards. Automatically acts as a safe no-op outside RecompLauncher.
- **Portable Recomp SDK:** Release zips bundle `dolrecomp` and `recomp-sdk/` for full developer extensibility.

## RecompLauncher Integration, Releases & CI

This project ships a schema-validated `recomplauncher.json` manifest and a headless setup helper (`SMG2RecompPrepare`) so players can install, configure, and play through [RecompLauncher](https://github.com/elripalda/RecompLauncher).

To package a clean, zero-game-data GitHub Release archive locally:
```bash
python tools/package_release.py --version 0.1.0
```
This validates `recomplauncher.json`, verifies zero copyrighted game files or compiled game modules are included, bundles all `Sys/GameSettings/SB4*.ini` files, and outputs `dist/SMG2Recomp-v0.1.0-Windows-x64.zip` (or `.tar.xz` on Linux/macOS).

### GitHub Actions CI
- **`.github/workflows/ci-fast.yml`:** Runs on every `push` to `main` and `pull_request` on `ubuntu-latest` (`submodules: false`) to run `tools/verify_clean_repo.py`, validate `recomplauncher.json` against the official schema, and syntax-check Python scripts.
- **`.github/workflows/release-builds.yml`:** Runs on `v*` version tags and manual `workflow_dispatch` triggers to build **Linux (`x64`)**, **macOS (`arm64`)**, and optional **Windows (`x64`)** release archives with Ninja + `sccache`, attach SHA-256 checksums, and publish GitHub Releases on version tags.

## Supported Discs

| Region | Disc ID | Revision | Retail Size | Redump CRC-32 | `main.dol` SHA-256 | `StaticRecompIdlePC` |
| --- | --- | --- | --- | --- | --- | --- |
| USA | `SB4E01` | Rev 0 | `4,699,979,776` | `fbc19306` | `abea6b0c498c4af90b17cfa08d54a01781186f097bee3e0761dbfb4838cbc281` | `0x805BCCB0` |
| Europe | `SB4P01` | Rev 0 | `4,699,979,776` | `04637269` | `90f5fc3441b316db685523d853cd70c14c2112cf87bb6277cc65aeaeb1ec7998` | `0x805BCCB0` |
| Japan | `SB4J01` | Rev 0 | `4,699,979,776` | `fd072a5f` | `9101742ecd663d1b3ceab42c6950bc6828936464d780970421e3439dc00f5af8` | `0x805BCCB0` |

## Repository Layout

```text
config/GameSettings/SB4*.ini     Super Mario Galaxy 2 (USA/EUR/JPN) runtime & GX/EFB settings
lib/ModernGekko/                 Submodule: ModernGekko runtime + RecompCore + DolRecomp
lib/RecompAchievements/          Submodule: Recomp Achievements SDK (Wii MEM1 + MEM2)
tools/smg2_controls.hpp          Wii Remote + Nunchuk & Co-Star Luma control presets
tools/smg2_features.hpp          Audio volume, Display/pacing settings, & save backups/autosave
tools/smg2_prepare.cpp           Headless Wii disc extractor & RecompLauncher setup helper
tools/smg2_run.cpp               Native runner (presets, Co-Star, Netplay, Achievements)
tools/smg2_netplay.cpp           2-Player Co-Star Luma Direct-IP UDP Netplay lobby
tools/find_idle_loops.py         Detects Revolution SDK OSThread::SelectThread idle PC
tools/verify_clean_repo.py       Verifies zero copyrighted game data is tracked in Git
tools/package_release.py         Builds clean RecompLauncher release zips
tools/test_release_e2e.py        End-to-end verifier for unpacked release zips & Netplay
setup.py                         End-to-end build, extract, recompile, and stage script
play.py                          Launcher helper for dist/SMG2Recomp/
```

## Credits & License

- **[DolRecomp](https://github.com/ExpansionPak/DolRecomp)** — PowerPC Gekko static recompiler (GPL-3.0)
- **[ModernGekko](https://github.com/ExpansionPak/ModernGekko)** & **[RecompCore](https://github.com/ExpansionPak/RecompCore)** — Native GameCube/Wii runtime (GPL-3.0 / Dolphin GPL-2.0+)
- **[GameCube Static Recomp Guide](https://github.com/Spaced1127/GameCube-Static-Recomp-Guide)** — Reference methodology for `StaticRecompIdlePC`, Clang module compilation, and clean distribution

This repository is licensed under the **GNU General Public License v3.0** (`LICENSE`), matching ModernGekko and DolRecomp.
