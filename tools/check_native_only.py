#!/usr/bin/env python3
"""Fail if a built runner still links a PowerPC JIT or interpreter core.

Usage: python tools/check_native_only.py <runner binary>
"""
import sys
from pathlib import Path

# Class and symbol names that only exist in Dolphin's emulating CPU cores.
MARKERS = [b"CachedInterpreter", b"Jit64", b"JIT64", b"JitArm64"]


def main() -> int:
    if len(sys.argv) != 2:
        print(__doc__.strip())
        return 2
    data = Path(sys.argv[1]).read_bytes()
    found = [m.decode() for m in MARKERS if m in data]
    if found:
        print(f"{sys.argv[1]}: emulating CPU core still linked ({', '.join(found)})")
        return 1
    print(f"{sys.argv[1]}: no PowerPC JIT or interpreter linked")
    return 0


if __name__ == "__main__":
    sys.exit(main())
