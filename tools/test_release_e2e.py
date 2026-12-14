#!/usr/bin/env python3
"""End-to-end verification script for an unpacked SMG2 RecompLauncher release."""

from __future__ import annotations

import argparse
import fnmatch
import os
import shutil
import subprocess
import sys
import tempfile
import time
import zipfile
from dataclasses import dataclass
from pathlib import Path


SUPPORTED_IDLE_PCS = {
    "SB4E01": "0x805BCCB0",
    "SB4P01": "0x805BCCB0",
    "SB4J01": "0x805BCCB0",
}


def _exe_name(stem: str) -> str:
    return f"{stem}.exe" if os.name == "nt" else stem


def _is_forbidden_recomp_module(path_str: str) -> bool:
    return fnmatch.fnmatch(Path(path_str).name.lower(), "gsb4*01_recomp.*")


@dataclass
class CheckResult:
    name: str
    passed: bool
    detail: str


def parse_status_txt(path: Path) -> dict[str, str]:
    if not path.is_file():
        return {}
    result: dict[str, str] = {}
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            result[k.strip()] = v.strip()
    return result


def send_stop_command(auto_dir: Path) -> None:
    cmd_dir = auto_dir / "commands"
    cmd_dir.mkdir(parents=True, exist_ok=True)
    tmp = auto_dir / "0001_stop.tmp"
    final = cmd_dir / "0001_stop.txt"
    tmp.write_text("command=stop\n", encoding="utf-8")
    tmp.replace(final)


def wait_for_boot_and_stop(
    proc: subprocess.Popen[str],
    auto_dir: Path,
    timeout_s: float,
) -> tuple[bool, dict[str, str], str]:
    status_path = auto_dir / "status.txt"
    deadline = time.monotonic() + timeout_s
    booted = False
    last_status: dict[str, str] = {}

    while time.monotonic() < deadline:
        if proc.poll() is not None:
            break
        last_status = parse_status_txt(status_path)
        if last_status.get("booted") == "1" and int(last_status.get("frame_count", "0") or "0") >= 5:
            booted = True
            break
        time.sleep(0.15)

    send_stop_command(auto_dir)
    try:
        stdout, _ = proc.communicate(timeout=20)
    except subprocess.TimeoutExpired:
        proc.kill()
        stdout, _ = proc.communicate()
        return False, last_status, stdout

    return booted and proc.returncode == 0, last_status, stdout


def check_release_layout(
    zip_path: Path | None,
    dir_path: Path | None,
    work_dir: Path,
) -> tuple[CheckResult, Path | None]:
    if zip_path is not None:
        if not zip_path.is_file():
            return CheckResult("1. Release layout", False, f"Zip not found: {zip_path}"), None
        release_dir = work_dir / "release"
        release_dir.mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(zip_path, "r") as zf:
            names = zf.namelist()
            bad = [
                n for n in names
                if _is_forbidden_recomp_module(n)
                or n.lower().endswith((".iso", ".rvz", ".wbfs", ".gcz", ".wia"))
                or n.endswith(("Game/sys/main.dol", "Game/sys/boot.bin"))
            ]
            if bad:
                return CheckResult("1. Release layout", False, f"Forbidden files in zip: {bad[:5]}"), None
            zf.extractall(release_dir)
    else:
        assert dir_path is not None
        if not dir_path.is_dir():
            return CheckResult("1. Release layout", False, f"Dir not found: {dir_path}"), None
        release_dir = dir_path
        bad_local = [p for p in release_dir.rglob("*") if p.is_file() and _is_forbidden_recomp_module(p.name)]
        if bad_local:
            return CheckResult("1. Release layout", False, f"Forbidden files in dir: {bad_local[:5]}"), None

    if not (release_dir / "recomplauncher.json").is_file():
        return CheckResult("1. Release layout", False, "Missing top-level recomplauncher.json"), None
    prep_name = _exe_name("SMG2RecompPrepare")
    runner_name = _exe_name("SMG2RecompRunner")
    if not (release_dir / prep_name).is_file():
        return CheckResult("1. Release layout", False, f"Missing {prep_name}"), None
    if not (release_dir / runner_name).is_file():
        return CheckResult("1. Release layout", False, f"Missing {runner_name}"), None

    return CheckResult("1. Release layout", True, str(release_dir)), release_dir


def check_prepare(
    release_dir: Path,
    game_input: Path,
    data_dir: Path,
    module_src: Path | None = None,
) -> CheckResult:
    exe = release_dir / _exe_name("SMG2RecompPrepare")
    cmd = [
        str(exe),
        "--data", str(data_dir),
        f"--game={game_input}",
    ]
    if module_src is not None:
        cmd.append("--skip-recomp")
    res = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
    if res.returncode != 0:
        return CheckResult("2. Prepare", False, f"Exit {res.returncode}: {res.stderr.strip()}")
    if "progress 1.000" not in res.stdout:
        return CheckResult("2. Prepare", False, "Missing 'progress 1.000' in stdout")

    main_dol = data_dir / "Game" / "sys" / "main.dol"
    boot_bin = data_dir / "Game" / "sys" / "boot.bin"
    if not main_dol.is_file() or not boot_bin.is_file():
        return CheckResult("2. Prepare", False, "Missing Game/sys/main.dol or boot.bin")

    disc_id = boot_bin.read_bytes()[:6].decode("ascii", errors="replace")
    if disc_id not in SUPPORTED_IDLE_PCS:
        return CheckResult("2. Prepare", False, f"Unsupported Disc ID in sys/boot.bin: '{disc_id}'")

    if module_src is not None:
        mod_dir = data_dir / "StaticRecompModules"
        mod_dir.mkdir(parents=True, exist_ok=True)
        dst_name = f"g{disc_id}_recomp{module_src.suffix}"
        shutil.copy2(module_src, mod_dir / dst_name)
        (mod_dir / f"g{disc_id}_recomp.stamp").write_text("smg2-native-v3-O2-thinlto-2048-idleopt\n", encoding="utf-8")

    ini_path = data_dir / "GameSettings" / f"{disc_id}.ini"
    if not ini_path.is_file():
        return CheckResult("2. Prepare", False, f"Missing GameSettings/{disc_id}.ini")
    ini_text = ini_path.read_text(encoding="utf-8", errors="replace")
    expected_idle_pc = SUPPORTED_IDLE_PCS[disc_id]
    if f"StaticRecompIdlePC = {expected_idle_pc}" not in ini_text:
        return CheckResult(
            "2. Prepare",
            False,
            f"Missing StaticRecompIdlePC = {expected_idle_pc} in {disc_id}.ini",
        )

    wii_ini = data_dir / "Config" / "WiimoteNew.ini"
    if not wii_ini.is_file():
        return CheckResult("2. Prepare", False, "Missing Config/WiimoteNew.ini")
    wii_text = wii_ini.read_text(encoding="utf-8", errors="replace")
    if "Extension = Nunchuk" not in wii_text or "Options/Sideways Wiimote = False" not in wii_text:
        return CheckResult("2. Prepare", False, "WiimoteNew.ini missing Nunchuk / Sideways Wiimote = False")

    return CheckResult("2. Prepare", True, f"Extracted & configured {disc_id}")


def check_prepare_idempotent(release_dir: Path, data_dir: Path) -> CheckResult:
    exe = release_dir / _exe_name("SMG2RecompPrepare")
    cmd = [str(exe), "--data", str(data_dir), "--skip-recomp"]
    res = subprocess.run(cmd, capture_output=True, text=True, timeout=60)
    if res.returncode != 0:
        return CheckResult("3. Prepare idempotent", False, f"Exit {res.returncode}: {res.stderr.strip()}")
    if "Already set up" not in res.stdout:
        return CheckResult("3. Prepare idempotent", False, "Missing 'Already set up' in stdout")
    return CheckResult("3. Prepare idempotent", True, "Already set up")


def check_control_presets(
    release_dir: Path,
    data_dir: Path,
    work_dir: Path,
    timeout_s: float,
) -> CheckResult:
    runner = release_dir / _exe_name("SMG2RecompRunner")
    presets = ["kbm", "gamepad-stick", "gamepad-gyro"]
    for preset in presets:
        auto_dir = work_dir / f"auto_{preset}"
        auto_dir.mkdir(parents=True, exist_ok=True)
        cmd = [
            str(runner),
            "--game", str(data_dir / "Game"),
            "--user-dir", str(data_dir),
            "--require-module",
            "--headless",
            "--graphics", "Null",
            "--audio", "Null",
            "--controls", preset,
            "--automation-dir", str(auto_dir),
        ]
        proc = subprocess.Popen(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        ok, status, out = wait_for_boot_and_stop(proc, auto_dir, timeout_s)
        if not ok:
            tail = " | ".join(out.strip().splitlines()[-3:])
            return CheckResult(
                "4. Control presets",
                False,
                f"Preset '{preset}' failed (rc={proc.returncode}, booted={status.get('booted')}): {tail}",
            )
    wii_ini = data_dir / "Config" / "WiimoteNew.ini"
    if not wii_ini.is_file():
        return CheckResult("4. Control presets", False, "WiimoteNew.ini missing after preset switch")
    return CheckResult("4. Control presets", True, f"Verified {', '.join(presets)}")


def check_netplay_loopback(
    release_dir: Path,
    data_dir: Path,
    work_dir: Path,
    timeout_s: float,
) -> CheckResult:
    runner = release_dir / _exe_name("SMG2RecompRunner")
    host_auto = work_dir / "auto_netplay_host"
    guest_auto = work_dir / "auto_netplay_guest"
    host_data = work_dir / "data_netplay_host"
    guest_data = work_dir / "data_netplay_guest"
    shutil.copytree(data_dir, host_data, dirs_exist_ok=True)
    shutil.copytree(data_dir, guest_data, dirs_exist_ok=True)
    host_auto.mkdir(parents=True, exist_ok=True)
    guest_auto.mkdir(parents=True, exist_ok=True)

    env = os.environ.copy()
    env["SMG2_NETPLAY_AUTO_START"] = "1"

    host_cmd = [
        str(runner),
        "--game", str(host_data / "Game"),
        "--user-dir", str(host_data),
        "--require-module",
        "--headless",
        "--graphics", "Null",
        "--audio", "Null",
        "--netplay-host",
        "--netplay-port", "2629",
        "--automation-dir", str(host_auto),
    ]
    guest_cmd = [
        str(runner),
        "--game", str(guest_data / "Game"),
        "--user-dir", str(guest_data),
        "--require-module",
        "--headless",
        "--graphics", "Null",
        "--audio", "Null",
        "--netplay-join", "127.0.0.1",
        "--netplay-port", "2629",
        "--automation-dir", str(guest_auto),
    ]

    host_proc = subprocess.Popen(
        host_cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env
    )
    time.sleep(0.5)
    guest_proc = subprocess.Popen(
        guest_cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env
    )

    deadline = time.monotonic() + max(timeout_s, 60.0)
    host_booted = False
    guest_booted = False
    while time.monotonic() < deadline:
        if host_proc.poll() is not None or guest_proc.poll() is not None:
            break
        if parse_status_txt(host_auto / "status.txt").get("booted") == "1":
            host_booted = True
        if parse_status_txt(guest_auto / "status.txt").get("booted") == "1":
            guest_booted = True
        if host_booted and guest_booted:
            break
        time.sleep(0.2)

    send_stop_command(host_auto)
    send_stop_command(guest_auto)

    try:
        host_out, _ = host_proc.communicate(timeout=10)
    except subprocess.TimeoutExpired:
        host_proc.kill()
        host_out, _ = host_proc.communicate()

    try:
        guest_out, _ = guest_proc.communicate(timeout=10)
    except subprocess.TimeoutExpired:
        guest_proc.kill()
        guest_out, _ = guest_proc.communicate()

    if not (host_booted and guest_booted):
        h_tail = " | ".join(host_out.strip().splitlines()[-3:])
        g_tail = " | ".join(guest_out.strip().splitlines()[-3:])
        return CheckResult(
            "5. Netplay loopback",
            False,
            f"Boot failed (host={host_booted} rc={host_proc.returncode} [{h_tail}], guest={guest_booted} rc={guest_proc.returncode} [{g_tail}])",
        )
    if "wiimote_map=1,2,0,0" not in host_out or "wiimote_map=1,2,0,0" not in guest_out:
        return CheckResult(
            "5. Netplay loopback",
            False,
            "Missing wiimote_map=1,2,0,0 in host or guest output",
        )
    if host_proc.returncode != 0 or guest_proc.returncode != 0:
        return CheckResult(
            "5. Netplay loopback",
            False,
            f"Non-zero exit (host={host_proc.returncode}, guest={guest_proc.returncode})",
        )
    return CheckResult("5. Netplay loopback", True, "Host & guest booted with wiimote_map=1,2,0,0")


def check_achievements(
    release_dir: Path,
    data_dir: Path,
    work_dir: Path,
    timeout_s: float,
) -> CheckResult:
    runner = release_dir / _exe_name("SMG2RecompRunner")
    auto_dir = work_dir / "auto_ach"
    auto_dir.mkdir(parents=True, exist_ok=True)
    ach_log = work_dir / "ach.log"

    env = os.environ.copy()
    env["RL_ACH_TEST"] = "1"
    env["RL_ACH_TEST_LOG"] = str(ach_log)

    cmd = [
        str(runner),
        "--game", str(data_dir / "Game"),
        "--user-dir", str(data_dir),
        "--require-module",
        "--headless",
        "--graphics", "Null",
        "--audio", "Null",
        "--automation-dir", str(auto_dir),
    ]
    proc = subprocess.Popen(
        cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env
    )
    ok, status, out = wait_for_boot_and_stop(proc, auto_dir, timeout_s)
    if not ok:
        tail = " | ".join(out.strip().splitlines()[-3:])
        return CheckResult(
            "6. Recomp Achievements",
            False,
            f"Runner failed (rc={proc.returncode}, booted={status.get('booted')}): {tail}",
        )
    if not ach_log.is_file():
        return CheckResult("6. Recomp Achievements", False, "ach.log was not created")
    log_text = ach_log.read_text(encoding="utf-8", errors="replace")
    if "wii" not in log_text.lower():
        return CheckResult("6. Recomp Achievements", False, "ach.log does not mention 'wii'")
    return CheckResult("6. Recomp Achievements", True, "ach.log initialized for wii")


def main() -> int:
    parser = argparse.ArgumentParser(description="E2E verification for SMG2 RecompLauncher release.")
    src_group = parser.add_mutually_exclusive_group(required=True)
    src_group.add_argument("--zip", type=Path, help="Path to release .zip")
    src_group.add_argument("--dir", type=Path, help="Path to unpacked release directory")

    game_group = parser.add_mutually_exclusive_group(required=True)
    game_group.add_argument("--disc", type=Path, help="Path to SB4E01/SB4P01/SB4J01 disc image (.iso/.rvz/.wbfs)")
    game_group.add_argument("--game-dir", type=Path, help="Path to extracted SB4E01/SB4P01/SB4J01 folder")

    parser.add_argument("--module", type=Path, default=None, help="Optional prebuilt static-recomp module to skip local compilation")
    parser.add_argument("--keep-temp", action="store_true", help="Keep temporary working directory")
    parser.add_argument("--timeout", type=float, default=35.0, help="Timeout per runner step (seconds)")
    args = parser.parse_args()

    game_input: Path = args.disc if args.disc is not None else args.game_dir
    work_dir = Path(tempfile.mkdtemp(prefix="smg2_e2e_"))
    results: list[CheckResult] = []

    try:
        res1, release_dir = check_release_layout(args.zip, args.dir, work_dir)
        results.append(res1)

        if release_dir is not None:
            data_dir = work_dir / "data"
            res2 = check_prepare(release_dir, game_input, data_dir, args.module)
            results.append(res2)

            if res2.passed:
                results.append(check_prepare_idempotent(release_dir, data_dir))
                results.append(check_control_presets(release_dir, data_dir, work_dir, args.timeout))
                results.append(check_netplay_loopback(release_dir, data_dir, work_dir, args.timeout))
                results.append(check_achievements(release_dir, data_dir, work_dir, args.timeout))
    finally:
        if args.keep_temp:
            print(f"Kept temp dir: {work_dir}")
        else:
            shutil.rmtree(work_dir, ignore_errors=True)

    print("\n=== SMG2 Release E2E Summary ===")
    all_passed = True
    for r in results:
        status = "PASS" if r.passed else "FAIL"
        if not r.passed:
            all_passed = False
        print(f"[{status}] {r.name:<24} {r.detail}")

    return 0 if all_passed else 1


if __name__ == "__main__":
    sys.exit(main())
