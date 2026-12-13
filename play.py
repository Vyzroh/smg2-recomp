#!/usr/bin/env python3
"""Launch Super Mario Galaxy 2 Recompiled (SB4E01).

Usage:
    python play.py                              # Opens the GUI launcher
    python play.py --direct                     # Boots directly into local play
    python play.py --direct --controls kbm      # Keyboard + Mouse preset
    python play.py --direct --controls gamepad-gyro   # DualSense/Switch Pro Gyro
    python play.py --direct --controls gamepad-stick  # Hybrid Right-Stick pointer
    python play.py --direct --single-player     # Disable P2 Co-Star Luma
    python play.py --netplay                    # Opens Online Co-Star Netplay menu
    python play.py --host --port 2626 --name Mario
    python play.py --join 192.168.1.50 --port 2626 --name Luma
"""
from __future__ import annotations

import argparse
import platform
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent
DIST_DIR = REPO_ROOT / "dist" / "SMG2Recomp"


def main() -> int:
    ap = argparse.ArgumentParser(description="Launch Super Mario Galaxy 2 Recompiled.")
    ap.add_argument("--direct", action="store_true", help="Launch runner directly (skip GUI launcher)")
    ap.add_argument(
        "--controls",
        choices=("auto", "gamepad-stick", "gamepad-gyro", "kbm"),
        help="Control preset for Wii Remote + Nunchuk",
    )
    ap.add_argument("--single-player", action="store_true", help="Disable Player 2 Co-Star Luma")
    ap.add_argument("--co-star", action="store_true", help="Enable Player 2 Co-Star Luma (default)")
    ap.add_argument("--auto-controllers", action="store_true", help="Re-detect controllers and regenerate WiimoteNew.ini")
    ap.add_argument("--netplay", action="store_true", help="Open Online Co-Star Netplay menu")
    ap.add_argument("--host", action="store_true", help="Host an Online Co-Star Netplay session")
    ap.add_argument("--join", metavar="HOST", help="Join an Online Co-Star Netplay host")
    ap.add_argument("--port", type=int, default=2626, help="UDP port for Netplay (default: 2626)")
    ap.add_argument("--name", default="Player", help="Nickname for Online Netplay")
    ap.add_argument("--buffer", default="auto", help="Netplay input buffer (auto or 1-20)")
    ap.add_argument("--graphics", choices=("Vulkan", "OGL"), help="Override graphics backend")
    ap.add_argument("--mute", action="store_true", help="Mute audio")
    args, passthrough = ap.parse_known_args()

    exe = ".exe" if platform.system() == "Windows" else ""
    use_runner = (
        args.direct
        or args.controls is not None
        or args.single_player
        or args.co_star
        or args.auto_controllers
        or args.netplay
        or args.host
        or args.join is not None
        or args.graphics is not None
        or args.mute
    )

    binary = DIST_DIR / (f"SMG2RecompRunner{exe}" if use_runner else f"SMG2Recomp{exe}")
    if not binary.is_file():
        print(
            f"Missing {binary}. Run `python setup.py --disc <path/to/smg2.iso|rvz>` first.",
            file=sys.stderr,
        )
        return 1

    cmd = [str(binary)]
    if use_runner:
        cmd += ["--user-dir", str(DIST_DIR / "user")]
        if args.controls:
            cmd += ["--controls", args.controls]
        if args.single_player:
            cmd.append("--single-player")
        elif args.co_star:
            cmd.append("--co-star")
        if args.auto_controllers:
            cmd.append("--auto-controllers")
        if args.graphics:
            cmd += ["--graphics", args.graphics]
        if args.mute:
            cmd.append("--mute")
        if args.netplay:
            cmd.append("--netplay-menu")
        elif args.host:
            cmd += ["--netplay-host", "--netplay-port", str(args.port), "--nickname", args.name, "--buffer", args.buffer]
        elif args.join:
            cmd += ["--netplay-join", args.join, "--netplay-port", str(args.port), "--nickname", args.name, "--buffer", args.buffer]
    cmd += passthrough

    return subprocess.run(cmd, cwd=DIST_DIR).returncode


if __name__ == "__main__":
    raise SystemExit(main())
