#!/usr/bin/env python3
"""Locate Revolution/Dolphin SDK SelectThread idle spin loops in a Wii/GC DOL.

ModernGekko's StaticRecomp core idle-skips at [Core] StaticRecompIdlePC.
Without it, OSThread's idle loop spins in recompiled code during VI/disc/DMA
waits and drags frame pacing below 59.94 Hz.

Usage:
    python tools/find_idle_loops.py work/game/sys/main.dol
    python tools/find_idle_loops.py work/game/sys/main.dol --all
"""
from __future__ import annotations

import argparse
import struct
from pathlib import Path


def text_sections(dol: bytes):
    offs = struct.unpack(">18I", dol[0:0x48])
    addrs = struct.unpack(">18I", dol[0x48:0x90])
    sizes = struct.unpack(">18I", dol[0x90:0xD8])
    for i in range(7):
        if sizes[i]:
            yield i, offs[i], addrs[i], sizes[i]


def s16(v: int) -> int:
    return v - 0x10000 if v & 0x8000 else v


def branch_target(w: int, pc: int) -> int | None:
    op = w >> 26
    if op == 18 and not (w & 2):
        li = w & 0x03FFFFFC
        if li & 0x02000000:
            li -= 0x04000000
        return pc + li
    if op == 16 and not (w & 2):
        return pc + s16(w & 0xFFFC)
    return None


def is_bl(w: int) -> bool:
    return (w >> 26) == 18 and (w & 3) == 1


def disasm_hint(w: int, pc: int) -> str:
    op = w >> 26
    rd, ra = (w >> 21) & 31, (w >> 16) & 31
    mem = {32: "lwz", 34: "lbz", 40: "lhz", 36: "stw", 38: "stb", 44: "sth"}
    if op in mem:
        return f"{mem[op]} r{rd}, {s16(w & 0xFFFF)}(r{ra})"
    if op == 10:
        return f"cmplwi cr{rd >> 2}, r{ra}, {w & 0xFFFF}"
    if op == 11:
        return f"cmpwi cr{rd >> 2}, r{ra}, {s16(w & 0xFFFF)}"
    if op in (16, 18):
        t = branch_target(w, pc)
        if t is not None:
            k = "bl" if (op == 18 and w & 1) else ("b" if op == 18 else f"bc {rd},{ra},")
            return f"{k} 0x{t:08X}"
    if w == 0x4E800020:
        return "blr"
    return f"op{op}"


def find_idle_loops(dol: bytes, include_all: bool = False, max_len: int = 6):
    results = []
    for idx, off, addr, size in text_sections(dol):
        words = struct.unpack(f">{size // 4}I", dol[off : off + size])
        for i, w in enumerate(words):
            pc = addr + i * 4
            if (w >> 26) not in (16, 18) or (w & 1):
                continue
            t = branch_target(w, pc)
            if t is None or t > pc:
                continue
            start = (t - addr) // 4
            body = words[start : i + 1]
            if not body or len(body) > max_len:
                continue
            if any(is_bl(x) for x in body):
                continue
            if any((x >> 26) in (36, 37, 38, 39, 44, 45) for x in body):
                continue
            if not any((x >> 26) in (32, 33, 34, 35, 40, 41) for x in body):
                continue
            # Standard Dolphin / Revolution SDK OSThread::SelectThread idle loop:
            #   bl OSEnableInterrupts
            # loop:
            #   lwz rX, offset(r13)   (or lis + lwz in some Revolution SDK builds)
            #   cmplwi/cmpwi rX, 0
            #   beq loop
            #   bl OSDisableInterrupts
            # Allow optional 1-instruction `nop` (0x60000000) loop-alignment padding
            # between `bl OSEnableInterrupts` and the spin loop (common in Wii Revolution SDK).
            prev_is_bl = (start > 0 and is_bl(words[start - 1])) or (
                start > 1 and words[start - 1] == 0x60000000 and is_bl(words[start - 2])
            )
            sdk_r13 = (
                len(body) == 3
                and (body[0] >> 26) == 32
                and ((body[0] >> 16) & 31) == 13
                and (body[1] >> 26) in (10, 11)
                and (body[1] & 0xFFFF) == 0
                and ((body[1] >> 16) & 31) == ((body[0] >> 21) & 31)
                and (body[2] >> 26) == 16
                and ((body[2] >> 21) & 31) == 12
                and prev_is_bl
                and i + 1 < len(words)
                and is_bl(words[i + 1])
            )
            sdk_lis = (
                len(body) == 4
                and (body[0] >> 26) == 15  # lis
                and (body[1] >> 26) == 32  # lwz
                and ((body[1] >> 16) & 31) == ((body[0] >> 21) & 31)
                and (body[2] >> 26) in (10, 11)
                and (body[2] & 0xFFFF) == 0
                and ((body[2] >> 16) & 31) == ((body[1] >> 21) & 31)
                and (body[3] >> 26) == 16
                and ((body[3] >> 21) & 31) == 12
                and prev_is_bl
                and i + 1 < len(words)
                and is_bl(words[i + 1])
            )
            sdk = sdk_r13 or sdk_lis
            if sdk or include_all:
                results.append((sdk, idx, t, pc, body))
    return results


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("dol", type=Path)
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--max-len", type=int, default=6)
    args = ap.parse_args()
    dol = args.dol.read_bytes()
    loops = find_idle_loops(dol, include_all=args.all, max_len=args.max_len)
    if not loops:
        print("No idle loop candidates found.")
        return 1
    for sdk, idx, start, end, body in loops:
        tag = "SDK-IDLE" if sdk else "spin"
        print(f"{tag:8} text{idx} 0x{start:08X}-0x{end:08X} (len={len(body)})")
        for j, w in enumerate(body):
            pc = start + j * 4
            print(f"           0x{pc:08X}: {w:08X}  {disasm_hint(w, pc)}")
        if sdk:
            print(f"         -> [Core] StaticRecompIdlePC = 0x{start:08X}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
