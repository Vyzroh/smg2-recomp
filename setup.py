#!/usr/bin/env python3
"""One-command setup for Super Mario Galaxy 2 Recompiled (SB4E01 / SB4P01 / SB4J01).

Builds the ModernGekko runtime + DolRecomp static recompiler, extracts your
legally dumped Super Mario Galaxy 2 Wii disc image (.iso, .rvz, .wbfs, .gcz,
.wia), detects the Revolution SDK OSThread::SelectThread idle loop address,
recompiles sys/main.dol (Broadway PowerPC -> C -> Clang -O3) into
g<DISC_ID>_recomp.dll/.so/.dylib, and stages a portable folder in dist/SMG2Recomp/.

No game files are included in or downloaded by this repository.

Usage:
    python setup.py --disc "path/to/Super Mario Galaxy 2 (USA) (En,Fr,Es).iso"
    python setup.py --disc "path/to/Super Mario Galaxy 2 (USA) (En,Fr,Es).rvz"
    python setup.py --game-dir "work/game" --skip-extract
"""
from __future__ import annotations

import argparse
import hashlib
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent
MODERNGEKKO_SRC = REPO_ROOT / "lib" / "ModernGekko"
BUILD_MG = REPO_ROOT / "build" / "mg"
BUILD_MOD = REPO_ROOT / "build" / "mod"
WORK_DATA = REPO_ROOT / "work" / "setup_data"
WORK_GAME = REPO_ROOT / "work" / "game"
DIST_DIR = REPO_ROOT / "dist" / "SMG2Recomp"
GAME_SETTINGS_DIR = REPO_ROOT / "config" / "GameSettings"

SUPPORTED_DISC_IDS = {"SB4E01", "SB4P01", "SB4J01"}


def game_ini_template(disc_id: str) -> Path:
    cand = GAME_SETTINGS_DIR / f"{disc_id}.ini"
    return cand if cand.is_file() else (GAME_SETTINGS_DIR / "SB4E01.ini")


def step(msg: str) -> None:
    print(f"\n==> {msg}", flush=True)


def find_vs_vcvars64() -> Path | None:
    if platform.system() != "Windows":
        return None
    vswhere = Path(
        r"C:\Program Files (x86)\Microsoft Visual Studio\Installer\vswhere.exe"
    )
    if vswhere.is_file():
        try:
            out = subprocess.check_output(
                [
                    str(vswhere),
                    "-latest",
                    "-products",
                    "*",
                    "-requires",
                    "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                    "-property",
                    "installationPath",
                ],
                text=True,
                stderr=subprocess.DEVNULL,
            ).strip()
            if out:
                cand = Path(out) / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
                if cand.is_file():
                    return cand
        except Exception:
            pass
    for base in (
        Path(r"C:\Program Files\Microsoft Visual Studio"),
        Path(r"C:\Program Files (x86)\Microsoft Visual Studio"),
    ):
        if not base.is_dir():
            continue
        for cand in sorted(base.glob("*/*/VC/Auxiliary/Build/vcvars64.bat"), reverse=True):
            if cand.is_file():
                return cand
    return None


def extra_tool_paths() -> list[str]:
    paths: list[str] = []
    home = Path.home()
    for p in (
        home / "scoop" / "apps" / "llvm" / "current" / "bin",
        home / "scoop" / "shims",
        Path(r"C:\Program Files\LLVM\bin"),
        Path(r"C:\Program Files\CMake\bin"),
    ):
        if p.is_dir():
            paths.append(str(p))
    return paths


def augmented_env() -> dict[str, str]:
    env = os.environ.copy()
    extras = extra_tool_paths()
    if extras:
        env["PATH"] = os.pathsep.join([env.get("PATH", "")] + extras)
    return env


def run_in_build_env(commands: list[list[str]], cwd: Path = REPO_ROOT) -> None:
    env = augmented_env()
    if platform.system() == "Windows":
        vcvars = find_vs_vcvars64()
        if not vcvars:
            raise RuntimeError(
                "Visual Studio 2022 (or Build Tools) with the 'Desktop development with C++' "
                "workload was not found. Install it and re-run setup.py."
            )
        extra_path = ";".join(extra_tool_paths())
        lines = [
            "@echo off",
            f'call "{vcvars}" >nul',
            "if errorlevel 1 exit /b 1",
        ]
        if extra_path:
            lines.append(f'set "PATH=%PATH%;{extra_path}"')
        for argv in commands:
            lines.append(subprocess.list2cmdline(argv))
            lines.append("if errorlevel 1 exit /b 1")
        with tempfile.NamedTemporaryFile(
            mode="w", suffix=".cmd", delete=False, encoding="utf-8"
        ) as tf:
            tf.write("\r\n".join(lines) + "\r\n")
            bat_path = Path(tf.name)
        try:
            res = subprocess.run(["cmd.exe", "/c", str(bat_path)], cwd=cwd, env=env)
            if res.returncode != 0:
                raise RuntimeError(f"Build step failed with exit code {res.returncode}")
        finally:
            bat_path.unlink(missing_ok=True)
    else:
        for argv in commands:
            res = subprocess.run(argv, cwd=cwd, env=env)
            if res.returncode != 0:
                raise RuntimeError(f"Build step failed with exit code {res.returncode}")


def check_prereqs(requested_toolchain: str) -> str:
    step("Checking build prerequisites")
    env = augmented_env()
    for tool in ("git", "cmake", "ninja"):
        found = shutil.which(tool, path=env["PATH"])
        if not found:
            raise RuntimeError(
                f"Required tool '{tool}' was not found on PATH.\n"
                "On Windows you can install them with Scoop: `scoop install cmake ninja llvm`"
            )
        print(f"  {tool:8s}: {found}")

    clang = shutil.which("clang", path=env["PATH"])
    if requested_toolchain == "auto":
        if clang:
            print(f"  clang   : {clang} (selected for fast -O3 static module)")
            return "clang"
        print("  clang   : not found (falling back to default compiler; install LLVM/Clang for best FPS)")
        return "auto"
    if requested_toolchain == "clang" and not clang:
        raise RuntimeError(
            "Requested --toolchain clang, but clang was not found on PATH.\n"
            "Install LLVM (e.g. `scoop install llvm`) or pass `--toolchain auto`."
        )
    return requested_toolchain


def ensure_submodules() -> None:
    step("Ensuring ModernGekko / RecompCore / DolRecomp / RecompAchievements submodules")
    if (MODERNGEKKO_SRC / "CMakeLists.txt").is_file() and (
        MODERNGEKKO_SRC / "vendor" / "dolphin" / "CMakeLists.txt"
    ).is_file():
        print("  Submodules already initialized.")
        return
    res = subprocess.run(
        ["git", "-c", "core.longpaths=true", "submodule", "update", "--init", "--recursive", "--depth", "1"],
        cwd=REPO_ROOT,
    )
    if res.returncode != 0:
        res = subprocess.run(
            ["git", "-c", "core.longpaths=true", "submodule", "update", "--init", "--recursive"],
            cwd=REPO_ROOT,
        )
        if res.returncode != 0:
            raise RuntimeError("Failed to initialize git submodules.")


def detect_idle_pc(main_dol: Path) -> int | None:
    sys.path.insert(0, str(REPO_ROOT / "tools"))
    import find_idle_loops

    loops = find_idle_loops.find_idle_loops(main_dol.read_bytes(), include_all=False)
    if not loops:
        return None
    return loops[0][2]


def write_game_ini(disc_id: str, idle_pc: int | None) -> Path:
    out_ini = REPO_ROOT / "build" / f"{disc_id}.ini"
    out_ini.parent.mkdir(parents=True, exist_ok=True)
    text = game_ini_template(disc_id).read_text(encoding="utf-8")
    if idle_pc is not None:
        text = re.sub(
            r"StaticRecompIdlePC\s*=\s*0x[0-9A-Fa-f]+",
            f"StaticRecompIdlePC = 0x{idle_pc:08X}",
            text,
        )
    out_ini.write_text(text, encoding="utf-8")
    return out_ini


def build_runtime(game_ini_override: Path | None = None) -> None:
    step("Building ModernGekko runtime, DolRecomp, SMG2RecompRunner & SMG2RecompPrepare")
    ini_path = game_ini_override or (GAME_SETTINGS_DIR / "SB4E01.ini")
    cfg_cmd = [
        "cmake",
        "-S",
        str(REPO_ROOT),
        "-B",
        str(BUILD_MG),
        "-G",
        "Ninja",
        "-DCMAKE_BUILD_TYPE=Release",
        f"-DMODERNGEKKO_GAME_SETTINGS_OVERRIDE={ini_path}",
    ]
    if platform.system() == "Windows":
        cfg_cmd += ["-DCMAKE_C_COMPILER=cl", "-DCMAKE_CXX_COMPILER=cl"]
    build_cmd = [
        "cmake",
        "--build",
        str(BUILD_MG),
        "--target",
        "dolrecomp",
        "moderngekko-port",
        "moderngekko-launcher",
        "smg2-runner",
        "smg2-prepare",
    ]
    run_in_build_env([cfg_cmd, build_cmd])


def extract_disc_with_prepare(disc_path: Path, game_dir: Path) -> None:
    step(f"Extracting Wii disc {disc_path.name} -> {game_dir}")
    exe = ".exe" if platform.system() == "Windows" else ""
    prep = BUILD_MG / f"SMG2RecompPrepare{exe}"
    if not prep.is_file():
        raise FileNotFoundError(f"Missing preparer binary: {prep}")
    WORK_DATA.mkdir(parents=True, exist_ok=True)
    res = subprocess.run(
        [str(prep), "--data", str(WORK_DATA), f"--game={disc_path}", "--skip-recomp", "--force"],
        cwd=REPO_ROOT,
    )
    if res.returncode != 0:
        raise RuntimeError("Wii disc extraction failed.")
    extracted = WORK_DATA / "Game"
    if not (extracted / "sys" / "main.dol").is_file():
        raise RuntimeError(f"Extraction did not produce {extracted / 'sys' / 'main.dol'}")
    if game_dir.exists():
        shutil.rmtree(game_dir)
    game_dir.parent.mkdir(parents=True, exist_ok=True)
    shutil.move(str(extracted), str(game_dir))


def verify_extracted_game(game_dir: Path) -> tuple[str, str, int | None]:
    step("Verifying extracted Super Mario Galaxy 2 files")
    boot_bin = game_dir / "sys" / "boot.bin"
    main_dol = game_dir / "sys" / "main.dol"
    if not boot_bin.is_file() or not main_dol.is_file():
        raise RuntimeError(f"Missing sys/boot.bin or sys/main.dol under {game_dir}")
    hdr = boot_bin.read_bytes()
    disc_id = hdr[0:6].decode("ascii", errors="replace")
    title = hdr[0x20:0x60].split(b"\x00")[0].decode("ascii", errors="replace")
    if disc_id not in SUPPORTED_DISC_IDS:
        raise RuntimeError(
            f"Unsupported Disc ID '{disc_id}' (expected one of {', '.join(sorted(SUPPORTED_DISC_IDS))})."
        )
    dol_sha = hashlib.sha256(main_dol.read_bytes()).hexdigest()
    idle_pc = detect_idle_pc(main_dol)
    print(f"  Disc ID          : {disc_id} ({title})")
    print(f"  main.dol size    : {main_dol.stat().st_size:,} bytes")
    print(f"  main.dol SHA-256 : {dol_sha}")
    if idle_pc is not None:
        print(f"  Idle loop PC     : 0x{idle_pc:08X}")
    else:
        print("  Idle loop PC     : not detected (using template default)")
    return disc_id, dol_sha, idle_pc


def recompile_game_module(game_dir: Path, disc_id: str, toolchain: str, opt_level: int) -> Path:
    step(f"Statically recompiling Super Mario Galaxy 2 ({disc_id}: Broadway -> C -> {toolchain} -O{opt_level})")
    exe = ".exe" if platform.system() == "Windows" else ""
    port = BUILD_MG / f"moderngekko-port{exe}"
    BUILD_MOD.mkdir(parents=True, exist_ok=True)
    # The game runs more code than main.dol holds, so lift the extended image.
    image_dir = REPO_ROOT / "work" / "module-image" / disc_id
    (image_dir / "sys").mkdir(parents=True, exist_ok=True)
    (image_dir / "files").mkdir(exist_ok=True)
    shutil.copy2(game_dir / "sys" / "boot.bin", image_dir / "sys" / "boot.bin")
    res = subprocess.run(
        [str(BUILD_MG / f"SMG2RecompPrepare{exe}"), "--emit-module-image", str(game_dir), str(image_dir / "sys" / "main.dol")],
        cwd=REPO_ROOT,
    )
    if res.returncode != 0:
        raise RuntimeError("Could not build the module image.")
    cmd = [
        str(port),
        "build",
        str(image_dir),
        "--backend",
        "c",
        "--opt-level",
        str(opt_level),
        "--output",
        str(BUILD_MOD),
    ]
    if toolchain != "auto":
        cmd += ["--toolchain", toolchain]
    # Same as SMG2RecompPrepare: direct calls between chunks of DOL text 0 and 1.
    os.environ["DOLRECOMP_C_DIRECT_CALLS"] = "0,1"
    run_in_build_env([cmd])

    suffix = ".dll" if platform.system() == "Windows" else (".dylib" if platform.system() == "Darwin" else ".so")
    mod_name = f"g{disc_id}_recomp{suffix}"
    mod = BUILD_MOD / mod_name
    if not mod.is_file():
        found = list(BUILD_MOD.rglob(mod_name))
        if not found:
            raise RuntimeError(f"Recompilation succeeded but {mod_name} was not found under {BUILD_MOD}")
        mod = found[0]
    print(f"  Module built     : {mod} ({mod.stat().st_size:,} bytes)")
    return mod


def stage_portable_dist(game_dir: Path, disc_id: str, module_path: Path, game_ini: Path) -> None:
    step(f"Staging portable Super Mario Galaxy 2 PC port -> {DIST_DIR}")
    exe = ".exe" if platform.system() == "Windows" else ""
    DIST_DIR.mkdir(parents=True, exist_ok=True)
    for name in (
        f"SMG2Recomp{exe}",
        f"SMG2RecompRunner{exe}",
        f"SMG2RecompPrepare{exe}",
        f"dolrecomp{exe}",
    ):
        src = BUILD_MG / name
        if src.is_file():
            shutil.copy2(src, DIST_DIR / name)
    shutil.copy2(module_path, DIST_DIR / module_path.name)

    sys_dst = DIST_DIR / "Sys"
    if sys_dst.exists():
        shutil.rmtree(sys_dst)
    shutil.copytree(BUILD_MG / "Sys", sys_dst)
    (sys_dst / "GameSettings").mkdir(parents=True, exist_ok=True)
    for ini in sorted(GAME_SETTINGS_DIR.glob("SB4*.ini")):
        shutil.copy2(ini, sys_dst / "GameSettings" / ini.name)
    shutil.copy2(game_ini, sys_dst / "GameSettings" / f"{disc_id}.ini")

    for extra in ("recomplauncher.json", "LICENSE"):
        p = REPO_ROOT / extra
        if p.is_file():
            shutil.copy2(p, DIST_DIR / extra)

    (DIST_DIR / "default-game.txt").write_text(str(game_dir.resolve()) + "\n", encoding="utf-8")
    (DIST_DIR / "user" / "Cache" / "Shaders").mkdir(parents=True, exist_ok=True)
    print(f"  Staged portable build in {DIST_DIR}")


def main() -> int:
    ap = argparse.ArgumentParser(description="Build & stage Super Mario Galaxy 2 Recompiled (USA / Europe / Japan).")
    ap.add_argument("--disc", type=Path, help="Path to your Super Mario Galaxy 2 (USA/Europe/Japan) .iso/.rvz/.wbfs")
    ap.add_argument("--game-dir", type=Path, default=WORK_GAME, help="Extracted game directory (default: work/game)")
    ap.add_argument("--skip-extract", action="store_true", help="Use an already-extracted --game-dir")
    ap.add_argument("--skip-runtime", action="store_true", help="Skip rebuilding ModernGekko if already built")
    ap.add_argument("--toolchain", default="auto", choices=("auto", "clang", "msvc", "gcc"))
    ap.add_argument("--opt-level", type=int, default=3, choices=(0, 1, 2, 3))
    args = ap.parse_args()

    toolchain = check_prereqs(args.toolchain)
    ensure_submodules()

    if not args.skip_runtime:
        build_runtime()

    game_dir = args.game_dir
    if not args.skip_extract:
        disc = args.disc
        if not disc:
            for ext in ("*.iso", "*.rvz", "*.wbfs", "*.gcz", "*.wia"):
                matches = sorted(REPO_ROOT.glob(ext))
                if matches:
                    disc = matches[0]
                    break
        if not disc:
            raise RuntimeError("No disc image specified or found. Pass --disc <path/to/smg2.iso|rvz>.")
        extract_disc_with_prepare(disc, game_dir)

    disc_id, _, idle_pc = verify_extracted_game(game_dir)
    game_ini = write_game_ini(disc_id, idle_pc)
    (BUILD_MG / "Sys" / "GameSettings").mkdir(parents=True, exist_ok=True)
    for ini in sorted(GAME_SETTINGS_DIR.glob("SB4*.ini")):
        shutil.copy2(ini, BUILD_MG / "Sys" / "GameSettings" / ini.name)
    shutil.copy2(game_ini, BUILD_MG / "Sys" / "GameSettings" / f"{disc_id}.ini")

    mod_path = recompile_game_module(game_dir, disc_id, toolchain, args.opt_level)
    stage_portable_dist(game_dir, disc_id, mod_path, game_ini)

    print("\nAll done! Run `python play.py` to launch Super Mario Galaxy 2 Recompiled.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
