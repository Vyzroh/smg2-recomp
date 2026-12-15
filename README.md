# Super Mario Galaxy 2 Recompiled

A native PC port and static recompilation of **Super Mario Galaxy 2** (**USA `SB4E01`**, **Europe `SB4P01`**, and **Japan `SB4J01`**) for **Windows**, **Linux**, and **macOS (Apple Silicon)**, powered by [DolRecomp](https://github.com/ExpansionPak/DolRecomp) and [ModernGekko](https://github.com/ExpansionPak/ModernGekko).

> **Legal Notice — No Game Files Included**  
> This project contains **zero Nintendo game files, disc images, or copyrighted assets**. You must provide your own legally dumped copy of *Super Mario Galaxy 2* (USA `SB4E01`, Europe `SB4P01`, or Japan `SB4J01`) as an `.iso`, `.rvz`, `.wbfs`, `.gcz`, `.wia`, or extracted folder.

## Features

- **Multi-Region Support:** Play **USA (`SB4E01`)**, **Europe (`SB4P01`)**, and **Japan (`SB4J01`)**.
- **HD up to 8K & Widescreen:** Render at `1x` Native up to `4K` (`3840x2160`), `5K` (`5120x2880`), or `8K` (`7680x4320`) with native `16:9` widescreen, `21:9` Ultrawide, `32:9` Super Ultrawide, `4:3`, VSync, MSAA, and up to `16x` Anisotropic Filtering.
- **Rock-Solid 60 FPS Pacing:** Locked to the game's native `59.94 Hz` tick so gameplay, physics, and audio stay smooth without speedups or stutter.
- **Flexible Controls:** Supports DualSense / DualShock 4 / Switch Pro native motion **Gyro**, **Hybrid Gamepad** (3D All-Stars style), and **Keyboard + Mouse**.
- **Local & Online 2P Co-Star Co-Op:** Play with a second player locally or online over Direct-IP UDP Netplay.
- **Audio Volume & Automatic Save Backups:** Adjust volume from RecompLauncher or live in-game hotkeys, with automatic rolling backups of your in-game saves plus optional quick-save slots.
- **Recomp Achievements:** Built-in Wii achievement & leaderboard support when launched through [RecompLauncher](https://github.com/elripalda/RecompLauncher).

---

## How to Play

### Option 1: RecompLauncher (Recommended)

1. Install **[RecompLauncher](https://github.com/elripalda/RecompLauncher)**.
2. Download the latest release for your OS from **[GitHub Releases](https://github.com/Vyzroh/smg2-recomp/releases/latest)** (or install it from RecompLauncher).
3. During **Easy Setup**, select your dumped *Super Mario Galaxy 2* disc image (`.iso`, `.rvz`, `.wbfs`, `.gcz`, `.wia`) or extracted folder.
   - Setup runs **once** — after extraction finishes, click **Play** anytime without re-running setup.
   - During first-time setup, RecompLauncher automatically downloads and caches a portable C compiler (`Cache/zig/`) and compiles your disc's `main.dol` into a native static-recomp module (`g<DISC_ID>_recomp`) — no Clang, CMake, Ninja, or Visual Studio required (requires internet during first-time setup or a pre-installed `zig`).
4. Customize **Display**, **Controls**, **Audio**, **Saves**, and **Multiplayer** directly in RecompLauncher's settings panel.

### Option 2: Standalone Release

1. Download the archive for your platform from **[GitHub Releases](https://github.com/Vyzroh/smg2-recomp/releases/latest)**:
   - Windows: `SMG2Recomp-v*-Windows-x64.zip`
   - Linux: `SMG2Recomp-v*-Linux-x64.tar.xz`
   - macOS: `SMG2Recomp-v*-macOS-arm64.tar.xz`
2. Extract the archive to a folder of your choice.
3. Run `SMG2Recomp.exe` (or `./SMG2Recomp` on Linux/macOS), choose your *Super Mario Galaxy 2* disc image when prompted, and click **Play**.

---

## Controls

You can switch presets anytime in RecompLauncher under **Controls** (or via `--controls <preset>`).

- **`Auto` (Default):** Automatically picks **Gamepad + Native Gyro** if a gyro-capable controller (DualSense, DualShock 4, Switch Pro) is connected, otherwise **Hybrid Gamepad**, or **Keyboard + Mouse** if no controller is plugged in.
- **Hybrid Gamepad (3D All-Stars Style):**
  - **Left Stick:** Move Mario / Tilt (Fluzzard & Star Ball)
  - **A (South):** Jump
  - **X / Y:** Spin Attack (Shake)
  - **B / RT:** Shoot Star Bit / Yoshi Tongue / Pull Star
  - **LT:** Crouch / Ground Pound / Long Jump (`Z`)
  - **LB / R3:** Center Camera (`C`)
  - **Right Stick (+ Mouse fallback on Windows):** Star Bit IR Pointer
  - **D-Pad:** Camera control
  - **Start / Back:** Pause / Map (`+` / `-`)
- **Gamepad + Native Gyro:**
  - Same face/stick controls as Hybrid Gamepad, plus true physical **IMU gyroscope** Star Bit aiming and Fluzzard/Star Ball tilt.
  - **R3 / RB:** Recenter pointer (`Right Stick` also nudges pointer).
- **Keyboard + Mouse:**
  - **WASD:** Move & Tilt
  - **Mouse:** 1:1 Star Bit IR Pointer
  - **Space:** Jump (`A`)
  - **Left Click / F / Q:** Spin Attack (Shake)
  - **Right Click:** Shoot Star Bit / Yoshi Tongue (`B`)
  - **Shift / Ctrl:** Crouch / Ground Pound (`Z`)
  - **E / Middle Click:** Center Camera (`C`)
  - **Arrow Keys:** D-Pad
  - **Enter / Esc:** `+` (Pause) · **Tab:** `-` (Map)
- **Local Player 2 (Co-Star Luma):** Enabled by default (`Controls → Local Player 2` in RecompLauncher). Player 2 uses a 2nd connected gamepad, or your Mouse when Player 1 plays on a single gamepad.

---

## In-Game Hotkeys & Audio Volume

| Shortcut | Action |
| --- | --- |
| `Ctrl + Up` / `Ctrl + =` / `Ctrl + Numpad+` | Volume `+5%` (unmutes if muted) |
| `Ctrl + Down` / `Ctrl + -` / `Ctrl + Numpad-` | Volume `-5%` |
| `Ctrl + M` | Mute / Unmute audio (remembers previous volume) |
| `F5` | Quick-Save (`StateSaves/quicksave.sav`) |
| `F9` | Quick-Load (`StateSaves/quicksave.sav`) |

You can also set your **Master Volume (%)** (`0–100%`) in RecompLauncher under **Audio** (`smg2.ini`).

---

## Saves & Automatic Backups

- **Built-in Game Saving + Auto-Backups (Default, Hardcore Safe):**
  - *Super Mario Galaxy 2* saves your progress automatically after collecting Power Stars, Grand Stars, and major milestones (or via **Pause → Save & Quit** on Starship Mario).
  - Every time the game saves, 5 rolling backups are automatically kept in `SaveBackups/` (`GameData_1.bin`–`GameData_5.bin`) with an on-screen confirmation.
  - Built-in saving and automatic `SaveBackups/` snapshots **preserve Hardcore Recomp Achievements**.
- **Optional Savestate Checkpoints (`F5`/`F9` & Timed Autosave):**
  - Need mid-level checkpoints? Enable **Savestate Autosave** (`Every 2/5/10/15 min`) or **Resume on Start** under **Saves** in RecompLauncher, or press `F5`/`F9` in-game.
  - *Note:* Creating a `F5` quick-save does not affect achievements, but **loading** any savestate (`F9` or **Resume on Start**) switches that session's Recomp Achievements to **Casual Mode**.

---

## Display & Graphics

Configure these under **Display** in RecompLauncher (saved automatically):

- **Internal Resolution:** `1x Native (640x528)` up to `6x (4K 3840x2160)`, `8x (5K 5120x2880)`, and `12x (8K 7680x4320)`.
- **Graphics Backend:** `Vulkan` (recommended) or `OpenGL`.
- **Aspect Ratio & Widescreen:** `Auto — Native 16:9`, `Force 16:9`, `Force 4:3`, `Ultrawide 21:9`, `Super Ultrawide 32:9`, or `Stretch to Window`.
- **VSync & Frame Pacing:** Locked to `59.94 Hz` so physics and music always run at authentic speed; VSync (`On` by default) prevents screen tearing.
- **Anisotropic Filtering & MSAA:** `1x`–`16x` Anisotropic Filtering (`16x` default), optional `2x`/`4x`/`8x` MSAA, and an optional **In-Game FPS Overlay** under Advanced Display settings.

---

## Online Co-Star Co-Op (Netplay)

Play 2-Player Co-Star Luma online with a friend over Direct-IP UDP:

1. Under **Multiplayer** in RecompLauncher, choose **Online Co-Star Netplay (Host / Join)** (or **Quick Host Online Co-Star (Port 2626)**), then click **Play**.
2. **Host:** Click **Host Online Co-Star** and share your IP address (use LAN, port-forward UDP `2626`, or a mesh VPN like Tailscale / ZeroTier).
3. **Friend:** Click **Join Online Co-Star**, enter the host's IP address and UDP port (`2626`), and mark **Ready** to launch together.

---

## Supported Discs

You can verify your own legal dump against these Redump hashes:

| Region | Disc ID | Revision | Size (Bytes) | Redump CRC-32 |
| --- | --- | --- | --- | --- |
| USA (En,Fr,Es) | `SB4E01` | Rev 0 | `4,699,979,776` | `fbc19306` |
| Europe (En,Fr,De,Es,It) | `SB4P01` | Rev 0 | `4,699,979,776` | `04637269` |
| Japan | `SB4J01` | Rev 0 | `4,699,979,776` | `fd072a5f` |

---

<details>
<summary><strong>Building from Source (Advanced / Developers)</strong></summary>

### Prerequisites
- **Windows:** Git, Python 3.10+, Visual Studio 2022 (Desktop development with C++), CMake, Ninja, and LLVM/Clang (`scoop install cmake ninja llvm`).
- **Linux / macOS:** CMake, Ninja, Clang, Python 3.10+, and the platform libraries listed in [ModernGekko-Template](https://github.com/ExpansionPak/ModernGekko-Template#dependencies).

### Build & Run
```bash
git clone --recurse-submodules https://github.com/Vyzroh/smg2-recomp.git
cd smg2-recomp
python setup.py --disc "path/to/Super Mario Galaxy 2.iso"
python play.py
```

`setup.py` builds the runtime and recompiler, extracts your disc locally into `work/game/`, recompiles `sys/main.dol` into a native module (`gSB4E01_recomp` / `gSB4P01_recomp` / `gSB4J01_recomp`), and stages a portable build in `dist/SMG2Recomp/`.

The game will not start without a valid native module, and the recompiled `main.dol` code runs natively from it. Code the module does not cover is still run by the bundled Dolphin JIT or interpreter: exception vectors, chunks that fail the self-modifying-code check, code outside `main.dol` (such as RELs loaded at runtime), and a few instructions the recompiler does not model (such as DMA `mtspr` and cache ops).

Run `SMG2RecompRunner --help` to see all available CLI flags (`--volume`, `--aspect`, `--vsync`, `--anisotropy`, `--msaa`, `--show-fps`, `--autosave`, `--resume-autosave`, `--controls`, `--netplay-menu`, etc.).

</details>

---

## Credits & License

- **[DolRecomp](https://github.com/ExpansionPak/DolRecomp)** — PowerPC Gekko static recompiler (`GPL-3.0`)
- **[ModernGekko](https://github.com/ExpansionPak/ModernGekko)** & **[RecompCore](https://github.com/ExpansionPak/RecompCore)** — Native GameCube/Wii runtime (`GPL-3.0` / Dolphin `GPL-2.0+`)
- This repository uses Vyzroh's forks of all three, on the `smg2-native` branch: [ModernGekko](https://github.com/Vyzroh/ModernGekko), [RecompCore](https://github.com/Vyzroh/RecompCore) and [DolRecomp](https://github.com/Vyzroh/DolRecomp). They add a CPU core with no PowerPC emulation, direct calls between recompiled functions, and tools for testing the native renderer. Each fork's README lists exactly how it differs from upstream.
- **[GameCube Static Recomp Guide](https://github.com/Spaced1127/GameCube-Static-Recomp-Guide)** — Reference methodology for `StaticRecompIdlePC` and clean recompilation workflows

Licensed under the **GNU General Public License v3.0** ([LICENSE](LICENSE)).
