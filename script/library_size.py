#!/usr/bin/env python3
"""Report how much flash and static RAM the library takes in a linked firmware.

Prints a Markdown table, also added to the GitHub job summary when there is one.
With --baseline, each number is compared with the ones in that file, if it
exists, and the file is then replaced with the new ones. CI keeps the file of
the last main build, so a pull request shows what it adds.

Only what the firmware links counts. Code and data placed in RAM count as RAM
only, although their load image takes flash as well. Run it in an ESP-IDF environment, whose
size tool reads the map file.

Usage: library_size.py <firmware.map> [--title TITLE] [--baseline FILE]
"""

import argparse
import json
import os
import subprocess
import sys
from pathlib import Path

LIBRARY = "libmicro-flac.a"


def run_size_tool(map_file, fmt):
    return subprocess.run(
        [sys.executable, "-m", "esp_idf_size", "--archives", "--format", fmt, map_file],
        capture_output=True,
        text=True,
    )


def read_sizes(map_file):
    # json2 is the format of ESP-IDF 6's tool, json that of ESP-IDF 5's
    errors = ""
    for fmt in ("json2", "json"):
        result = run_size_tool(map_file, fmt)
        if result.returncode == 0:
            break
        errors += f"esp_idf_size --format {fmt} failed:\n{result.stderr}\n"
    else:
        sys.exit(errors)

    archives = json.loads(result.stdout)
    entry = next((v for k, v in archives.items() if Path(k).name == LIBRARY), None)
    if entry is None:
        sys.exit(f"{LIBRARY} is not in {map_file}")

    if "memory_types" in entry:
        # By section, as some chips have one "Flash" memory type and others two
        sections = {}
        for memory in entry["memory_types"].values():
            for name, section in memory["sections"].items():
                sections[name] = sections.get(name, 0) + section["size"]
        code = sections.pop(".flash.text", 0)
        data = sum(v for k, v in sections.items() if k.startswith(".flash."))
        ram = sum(v for k, v in sections.items() if not k.startswith(".flash."))
    else:
        code = entry[".flash.text"]
        data = entry[".flash.rodata"]
        ram = entry["ram_st_total"]

    return {
        "Flash, code": code,
        "Flash, constants": data,
        "Flash, total": code + data,
        "Static RAM": ram,
    }


def read_baseline(path):
    # Only a comparison is lost without it, so an unreadable file is no error
    try:
        sizes = json.loads(path.read_text())
    except (OSError, ValueError):
        return {}
    if not isinstance(sizes, dict):
        return {}
    return {k: v for k, v in sizes.items() if isinstance(v, int)}


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("map_file")
    parser.add_argument("--title", default="Library size")
    parser.add_argument("--baseline", type=Path)
    args = parser.parse_args()

    sizes = read_sizes(args.map_file)
    baseline = read_baseline(args.baseline) if args.baseline else {}

    lines = [f"### {args.title}", "", "| Bytes | Now | Change from main |", "| --- | ---: | ---: |"]
    for name, size in sizes.items():
        change = f"{size - baseline[name]:+,}" if name in baseline else "not known"
        lines.append(f"| {name} | {size:,} | {change} |")
    report = "\n".join(lines) + "\n"

    print(report)
    if "GITHUB_STEP_SUMMARY" in os.environ:
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as summary:
            summary.write(report + "\n")

    if args.baseline:
        args.baseline.parent.mkdir(parents=True, exist_ok=True)
        args.baseline.write_text(json.dumps(sizes) + "\n")


if __name__ == "__main__":
    main()
