#!/usr/bin/env python3
"""Compare two outputs of ab_run.sh: compare.py [--from release|base] [CONFIG...] (default: base, all there is)."""
import pathlib
import re
import statistics
import sys

RESULTS = pathlib.Path(__file__).resolve().parent.parent / "build/results"
ROW = re.compile(r"^  (Full frame|\d+ byte chunks)\s+([\d.]+)\s+[\d.]+x\s+([\d.]+)\s+[\d.]+x")
SUITE = re.compile(r"^\s{3}((?:16|24)-bit / 48 kHz.*|case .*)$")


def tables(path):
    """{(suite, input): (ms with CRC off, ms with CRC on)}"""
    found, suite = {}, "?"
    for line in path.read_text(errors="replace").splitlines():
        if m := SUITE.match(line):
            suite = m[1].strip()
        if m := ROW.match(line):
            found[suite, m[1]] = float(m[2]), float(m[3])
    return found


args = sys.argv[1:]
old = "base"
if args[:1] == ["--from"]:
    old, args = args[1], args[2:]
configs = args or sorted(p.name.removesuffix(f"_{old}.txt") for p in RESULTS.glob(f"*_{old}.txt"))
changes = {}
for config in configs:
    base, new = (tables(RESULTS / f"{config}_{v}.txt") for v in (old, "new"))
    print(f"\n{config}: ms, CRC off and on")
    if not base or base.keys() != new.keys():
        print("  incomplete results")
        continue
    for key in base:
        text = ""
        for crc in (0, 1):
            change = 100 * (new[key][crc] / base[key][crc] - 1)
            changes.setdefault((*key, crc), []).append(change)
            text += f"{base[key][crc]:10.2f} -> {new[key][crc]:9.2f} ({change:+5.1f}%)"
        print(f"  {key[0]:34s} {key[1]:17s}{text}")
if len(configs) > 1 and all(c.startswith("esp32") and "internal" not in c for c in configs):
    print("\nmean change over the placements")
    for (suite, chunk, crc), each in changes.items():
        print(f"  {suite} {chunk:17s} crc {'on ' if crc else 'off'} {statistics.mean(each):+5.1f}%  ({min(each):+.1f} to {max(each):+.1f})")
