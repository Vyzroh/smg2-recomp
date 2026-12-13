#!/usr/bin/env python3
"""Verify that no Nintendo game files, disc images, or extracted assets are tracked by git."""
from __future__ import annotations

import shutil
import subprocess
import sys
from pathlib import Path


def _find_git() -> str:
    for cand in (
        Path(r"C:\Program Files\Git\cmd\git.exe"),
        Path(r"C:\Program Files\Git\bin\git.exe"),
    ):
        if cand.is_file():
            return str(cand)
    found = shutil.which("git")
    if not found:
        raise RuntimeError("git was not found on PATH")
    return found


FORBIDDEN_EXTS = {
    ".iso", ".rvz", ".gcm", ".gcz", ".wia", ".wbfs", ".ciso", ".tgc", ".wad",
    ".dol", ".rel", ".bnr", ".thp", ".gci", ".arc", ".rarc", ".szs",
    ".brsar", ".brstm", ".ast", ".bmd", ".bdl", ".tmd", ".tik", ".cert",
    ".sav", ".profraw", ".profdata",
}
FORBIDDEN_DIRS = {"work", "iso", "extracted", "generated", "user", "game", "wii", "dist", "build"}
MAX_NON_SUBMODULE_BYTES = 10 * 1024 * 1024  # 10 MB


def main() -> int:
    repo_root = Path(__file__).resolve().parent.parent
    git = _find_git()
    out = subprocess.check_output(
        [git, "ls-files", "--cached", "--others", "--exclude-standard", "-z"],
        cwd=repo_root,
    )
    tracked = sorted({p for p in out.decode("utf-8", errors="replace").split("\0") if p})

    violations: list[str] = []
    for rel in tracked:
        p = Path(rel)
        parts_lower = [part.lower() for part in p.parts]
        if any(part in FORBIDDEN_DIRS for part in parts_lower[:-1]):
            violations.append(f"Forbidden directory: {rel}")
        if p.suffix.lower() in FORBIDDEN_EXTS:
            violations.append(f"Forbidden extension ({p.suffix}): {rel}")
        full = repo_root / p
        if full.is_file() and full.stat().st_size > MAX_NON_SUBMODULE_BYTES:
            violations.append(
                f"Oversized tracked file ({full.stat().st_size:,} bytes): {rel}"
            )

    if violations:
        print("FAIL: Clean-repo check found forbidden tracked files:", file=sys.stderr)
        for v in violations:
            print(f"  - {v}", file=sys.stderr)
        return 1

    print(f"OK: Checked {len(tracked)} tracked files — zero game data or copyrighted assets.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
