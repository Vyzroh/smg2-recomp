#!/usr/bin/env python3
"""Package a clean, zero-game-data RecompLauncher release archive for SMG2 Recomp.

Produces:
    dist/SMG2Recomp-v<version>-Windows-x64.zip   (on Windows)
    dist/SMG2Recomp-v<version>-Linux-x64.tar.xz  (on Linux)
    dist/SMG2Recomp-v<version>-macOS-arm64.tar.xz (on macOS)

Every archive places `recomplauncher.json` at the top level alongside the
portable binaries (`SMG2Recomp`, `SMG2RecompRunner`, `SMG2RecompPrepare`,
`dolrecomp`, `recomp-sdk/`, `Sys/`). Strictly excludes any disc image, DOL/REL,
extracted `Game/`, compiled game module (`gSB4*01_recomp.*`), or `recompdata/`.

Usage:
    python tools/package_release.py              # version from VERSION file
    python tools/package_release.py --version 0.1.1
"""
from __future__ import annotations

import argparse
import fnmatch
import hashlib
import json
import platform
import sys
import tarfile
import urllib.request
import zipfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
BUILD_DIR = REPO_ROOT / "build" / "mg"
DIST_DIR = REPO_ROOT / "dist"
MANIFEST_PATH = REPO_ROOT / "recomplauncher.json"
VERSION_PATH = REPO_ROOT / "VERSION"
SCHEMA_URLS = (
    "https://raw.githubusercontent.com/elripalda/RecompLauncher/main/docs/recomplauncher.schema.json",
    "https://recomplauncher.com/schema/recomplauncher.json",
)

FORBIDDEN_EXTS = {
    ".iso", ".rvz", ".gcm", ".gcz", ".wia", ".wbfs", ".ciso", ".tgc", ".wad",
    ".dol", ".rel", ".bnr", ".thp", ".gci", ".arc", ".rarc", ".szs",
    ".brsar", ".brstm", ".ast", ".bmd", ".bdl", ".sav", ".profraw", ".profdata",
}
FORBIDDEN_NAMES = {
    "default-game.txt",
    "config.ini",
    "gsb4e01_recomp.dll",
    "gsb4e01_recomp.so",
    "gsb4e01_recomp.dylib",
    "gsb4p01_recomp.dll",
    "gsb4p01_recomp.so",
    "gsb4p01_recomp.dylib",
    "gsb4j01_recomp.dll",
    "gsb4j01_recomp.so",
    "gsb4j01_recomp.dylib",
}


def validate_manifest(skip_remote_schema: bool = False) -> None:
    manifest = json.loads(MANIFEST_PATH.read_text(encoding="utf-8"))
    if manifest.get("format") != 1:
        raise ValueError("recomplauncher.json must have format=1")
    if not skip_remote_schema:
        try:
            import jsonschema  # type: ignore
        except ImportError:
            print("  (Note: install `jsonschema` to run full JSON Schema validation)")
            return
        schema = None
        last_err: Exception | None = None
        for url in SCHEMA_URLS:
            try:
                req = urllib.request.Request(url, headers={"User-Agent": "SMG2Recomp-Packager/1.0"})
                with urllib.request.urlopen(req, timeout=15) as resp:
                    schema = json.loads(resp.read().decode("utf-8"))
                break
            except Exception as exc:
                last_err = exc
        if schema is None:
            raise RuntimeError(f"Could not fetch RecompLauncher schema: {last_err}")
        jsonschema.validate(instance=manifest, schema=schema)
        print("  Schema check: PASS (against official recomplauncher.schema.json)")


def audit_archive_entries(entries: list[str]) -> None:
    if "recomplauncher.json" not in entries:
        raise RuntimeError("Archive is missing top-level recomplauncher.json")
    for entry in entries:
        p = Path(entry)
        parts_lower = [part.lower() for part in p.parts]
        if any(bad in parts_lower for bad in ("game", "recompdata", "user", "work")) or (
            parts_lower and parts_lower[0] == "wii"
        ):
            raise RuntimeError(f"Forbidden directory in release archive: {entry}")
        if p.name.lower() in FORBIDDEN_NAMES or fnmatch.fnmatch(p.name.lower(), "gsb4*01_recomp.*"):
            raise RuntimeError(f"Forbidden file in release archive: {entry}")
        if p.suffix.lower() in FORBIDDEN_EXTS:
            raise RuntimeError(f"Forbidden game-data extension in release archive: {entry}")
    print(f"  Audit check : PASS ({len(entries)} files, zero game data)")


def read_version() -> str:
    ver = VERSION_PATH.read_text(encoding="utf-8").strip().lstrip("v")
    if not ver:
        raise ValueError(f"{VERSION_PATH} is empty")
    return ver


def collect_release_files() -> list[tuple[Path, str]]:
    exe = ".exe" if platform.system() == "Windows" else ""
    files: list[tuple[Path, str]] = [
        (MANIFEST_PATH, "recomplauncher.json"),
        (REPO_ROOT / "LICENSE", "LICENSE"),
    ]
    for name in (
        f"SMG2Recomp{exe}",
        f"SMG2RecompRunner{exe}",
        f"SMG2RecompPrepare{exe}",
        f"dolrecomp{exe}",
    ):
        p = BUILD_DIR / name
        if not p.is_file():
            raise FileNotFoundError(
                f"Missing built binary: {p}. Run `python setup.py` first."
            )
        files.append((p, name))

    # Bundle portable open-source static-recomp module SDK (zero game data) so
    # SMG2RecompPrepare can compile gSB4*01_recomp locally via auto-cached Zig.
    dolphin_dir = REPO_ROOT / "lib" / "ModernGekko" / "vendor" / "dolphin"
    sdk_roots = [
        (dolphin_dir / "module-template", "recomp-sdk/module-template"),
        (dolphin_dir / "GXRuntime" / "include", "recomp-sdk/GXRuntime/include"),
        (dolphin_dir / "GXRuntime" / "src" / "core", "recomp-sdk/GXRuntime/src/core"),
        (dolphin_dir / "Source" / "Core" / "Core" / "PowerPC" / "StaticRecomp", "recomp-sdk/StaticRecomp"),
    ]
    for src_root, arc_prefix in sdk_roots:
        if not src_root.is_dir():
            raise FileNotFoundError(f"Missing recomp-sdk source directory: {src_root}")
        for item in sorted(src_root.rglob("*")):
            if item.is_file() and item.suffix.lower() in (".c", ".h", ".hpp", ".py", ".txt", ".cmake", ".in", ".exports"):
                rel = f"{arc_prefix}/{item.relative_to(src_root).as_posix()}"
                files.append((item, rel))

    sys_dir = BUILD_DIR / "Sys"
    if not sys_dir.is_dir():
        raise FileNotFoundError(f"Missing Sys/ directory: {sys_dir}")
    for item in sorted(sys_dir.rglob("*")):
        if item.is_file():
            rel = "Sys/" + item.relative_to(sys_dir).as_posix()
            files.append((item, rel))

    ini_overrides = sorted((REPO_ROOT / "config" / "GameSettings").glob("SB4*.ini"))
    if not ini_overrides:
        raise FileNotFoundError("Missing config/GameSettings/SB4*.ini files")
    override_arcs = {f"Sys/GameSettings/{p.name}" for p in ini_overrides}
    files = [(src, arc) for src, arc in files if arc not in override_arcs]
    for ini_path in ini_overrides:
        files.append((ini_path, f"Sys/GameSettings/{ini_path.name}"))
    return files


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(1024 * 1024):
            h.update(chunk)
    return h.hexdigest()


def main() -> int:
    ap = argparse.ArgumentParser(description="Package a clean RecompLauncher release archive.")
    ap.add_argument(
        "--version",
        default=None,
        help="Release version (defaults to the VERSION file; must match it if given)",
    )
    ap.add_argument("--skip-schema", action="store_true", help="Skip online JSON schema check")
    args = ap.parse_args()

    ver = read_version()
    if args.version is not None and args.version.lstrip("v") != ver:
        print(
            f"error: --version {args.version} does not match VERSION file ({ver}). "
            "Bump VERSION instead of passing a different label.",
            file=sys.stderr,
        )
        return 1

    print("==> Validating recomplauncher.json")
    validate_manifest(skip_remote_schema=args.skip_schema)

    files = collect_release_files()
    audit_archive_entries([arc for _, arc in files])

    DIST_DIR.mkdir(parents=True, exist_ok=True)
    sys_name = platform.system()
    arch = "arm64" if platform.machine().lower() in ("arm64", "aarch64") else "x64"

    if sys_name == "Windows":
        out_path = DIST_DIR / f"SMG2Recomp-v{ver}-Windows-{arch}.zip"
        with zipfile.ZipFile(out_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
            for src, arc in files:
                zf.write(src, arc)
        with zipfile.ZipFile(out_path, "r") as zf:
            audit_archive_entries(zf.namelist())
    else:
        os_tag = "macOS" if sys_name == "Darwin" else "Linux"
        out_path = DIST_DIR / f"SMG2Recomp-v{ver}-{os_tag}-{arch}.tar.xz"
        with tarfile.open(out_path, "w:xz") as tf:
            for src, arc in files:
                tf.add(src, arcname=arc)
        with tarfile.open(out_path, "r:xz") as tf:
            audit_archive_entries(tf.getnames())

    print(f"\n==> Packaged: {out_path}")
    print(f"    Size    : {out_path.stat().st_size:,} bytes")
    print(f"    SHA-256 : {sha256_file(out_path)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
