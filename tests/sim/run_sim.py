#!/usr/bin/env python3
"""Estimate decode speed on an ESP32 chip without a board. See README.md.

  run_sim.py                               the working tree on the ESP32-S3, 16-bit clip
  run_sim.py main .                        compare source trees or commits ("." is the working tree)
  run_sim.py --chip esp32 --memory internal main .
  run_sim.py --clip clip_24bit --clip other.flac --chunk 0,1000,100 main .
  run_sim.py --define MICRO_FLAC_DECODE_SLICE_SAMPLES=256 .
  run_sim.py --profile .                   where the time goes, by function
"""

import argparse
import concurrent.futures
import glob
import hashlib
import os
import pathlib
import random
import shutil
import statistics
import subprocess
import sys

HERE = pathlib.Path(__file__).resolve().parent
ROOT = HERE.parent.parent
CLIPS = ROOT / "examples/decode_benchmark/main"
TOOLS = pathlib.Path.home() / ".espressif/tools"
# ESP-IDF's flags for each chip, with the component's -O2
COMMON = ["-O2", "-g1", "-w", "-ffunction-sections", "-fdata-sections", "-fstrict-volatile-bitfields",
          "-fno-jump-tables", "-fno-tree-switch-conversion", "-DESP_PLATFORM", "-DNDEBUG"]
CXX = ["-std=gnu++2b", "-fno-exceptions", "-fno-rtti", "-fuse-cxa-atexit", "-fno-threadsafe-statics"]
NO_BUILTIN = ["-mlongcalls", "-fno-builtin-memcpy", "-fno-builtin-memset", "-fno-builtin-bzero",
              "-fno-builtin-stpcpy", "-fno-builtin-strncpy"]
PSRAM_FIX = ["-mfix-esp32-psram-cache-issue", "-mfix-esp32-psram-cache-strategy=memw"]
CHIPS = {
    "esp32s3": dict(mhz=240, flags=[*NO_BUILTIN, "-mdisable-hardware-atomics"], rom="esp32s3_rev0_rom.elf",
                    ld=["esp32s3.rom.ld", "esp32s3.rom.libgcc.ld", "esp32s3.rom.newlib.ld"]),
    "esp32": dict(mhz=240, flags=[*NO_BUILTIN, *PSRAM_FIX, "-DSIM_ESP32"], rom="esp32_rev0_rom.elf",
                  ld=["esp32.rom.ld", "esp32.rom.libgcc.ld"]),
    # Revision 1.x: no Zbb
    "esp32p4": dict(mhz=360, flags=["-march=rv32imafc_zicsr_zifencei", "-mabi=ilp32f"]),
}
MEMORY = {"psram": "MICRO_FLAC_MEMORY_PREFER_PSRAM", "internal": "MICRO_FLAC_MEMORY_PREFER_INTERNAL"}


def sh(args, **kw):
    r = subprocess.run([str(a) for a in args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, **kw)
    if r.returncode:
        sys.exit(f"failed: {' '.join(str(a) for a in args)}\n{r.stdout[-4000:]}")
    return r.stdout


def toolchain(chip):
    kind, name = ("riscv32-esp-elf", "riscv32-esp-elf") if chip == "esp32p4" else ("xtensa-esp-elf", f"xtensa-{chip}-elf")
    # The README's board figures come from ESP-IDF 5.5's GCC 14
    every = sorted(glob.glob(str(TOOLS / kind / "esp-14*" / kind / "bin" / f"{name}-gcc")))
    if not every:
        sys.exit(f"{name}-gcc 14 not found: install ESP-IDF 5.5's tools")
    return every[-1][: -len("gcc")]


def source_tree(work, version):
    """A directory as it is, or a commit's files."""
    if version == "." or os.path.isdir(version):
        return ROOT if version == "." else pathlib.Path(version).resolve()
    commit = sh(["git", "-C", ROOT, "rev-parse", "--short", version]).strip()
    root = work / f"src_{commit}"
    if not (root / "src").exists():
        root.mkdir(parents=True, exist_ok=True)
        tar = subprocess.run(["git", "-C", ROOT, "archive", commit, "src", "include"], check=True,
                             stdout=subprocess.PIPE).stdout
        subprocess.run(["tar", "-x", "-C", root], input=tar, check=True)
    return root


def build(work, chip, version, memory, defines, flags, main="decode_main.cpp", library=None, placements=1):
    """Compile a source tree and link it with a test program, once for each placement: the same
    objects in another order and at another offset. Returns a directory for each."""
    c, tc, root = CHIPS[chip], toolchain(chip), source_tree(work, version)
    key = hashlib.sha1(repr((str(root), chip, memory, defines, flags, main)).encode()).hexdigest()[:10]
    out = work / f"build_{key}"
    shutil.rmtree(out, ignore_errors=True)
    out.mkdir(parents=True)
    idf = pathlib.Path(os.environ.get("IDF_PATH", os.path.expanduser("~/esp/esp-idf")))
    ogg = ROOT / "lib/micro-ogg-demuxer"
    xtensa = chip != "esp32p4"
    inc = [f"-I{d}" for d in [HERE / "stubs/common", HERE / f"stubs/{'esp32' if chip == 'esp32' else 'esp32s3'}", HERE,
                              root / "include", root / "src", ogg / "include",
                              *([idf / f"components/xtensa/{chip}/include"] if xtensa else [])]]
    # The decoder's files; the linker would drop the encoder's
    names = library or ["flac_decoder", "decorrelation", "lpc", "pcm_packing", "crc", "frame_header"]
    sources = [*(root / f"src/{n}.cpp" for n in names), *(root.glob("src/xtensa/*.S") if xtensa else []),
               *([] if library else ogg.glob("src/*.cpp")), HERE / main]

    def one(path):
        obj = out / f"{path.name}.o"
        sh([tc + "g++", *c["flags"], *COMMON, *(CXX if path.suffix == ".cpp" else []), f"-D{MEMORY[memory]}",
            *(f"-D{d}" for d in defines), *flags, *inc, "-c", path, "-o", obj])
        return obj

    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        objs = list(pool.map(one, sources))
    link = [tc + "g++", *c["flags"], "-nostartfiles", "-nodefaultlibs", "-Wl,--gc-sections",
            "-Wl,--no-warn-rwx-segments", "-Wl,-u,sim_main", f"-L{HERE}"]
    if xtensa:
        ld = idf / f"components/esp_rom/{chip}/ld"
        for script in [HERE / f"{chip}.ld", *(ld / name for name in c["ld"])]:
            link += ["-T", script]
    else:
        link += ["-Wl,--no-relax", "-T", HERE / "esp32p4.ld"]

    def place(k):
        place_dir = out / f"place{k}"
        place_dir.mkdir()
        order = list(objs)
        if k:
            random.Random(k).shuffle(order)
        (place_dir / "pad.S").write_text(f'.section .text.sim_pad,"ax"\n.global sim_pad\nsim_pad: .space {(k * 1364) & ~3}\n')
        sh([tc + "gcc", *c["flags"], "-c", place_dir / "pad.S", "-o", place_dir / "pad.o"])
        pad = [place_dir / "pad.o", "-Wl,-u,sim_pad"] if k else []
        sh([*link, *pad, *order, "-o", place_dir / "target.elf", "-Wl,--start-group", "-lc", "-lgcc", "-lstdc++",
            "-Wl,--end-group"])
        (place_dir / "target.dis").write_text(sh([tc + "objdump", "-d", place_dir / "target.elf"]))
        return place_dir

    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        return list(pool.map(place, range(placements)))


def prepare(work, chip):
    """Build the simulator and get the chip's ROM."""
    work.mkdir(parents=True, exist_ok=True)
    name = "riscv_sim" if chip == "esp32p4" else "xtensa_sim"
    source, binary = HERE / f"{name}.cpp", work / name
    if not binary.exists() or binary.stat().st_mtime < source.stat().st_mtime:
        sh(["c++", "-std=c++17", "-O3", "-o", binary, source])
    if chip != "esp32p4":
        rom = sorted(glob.glob(str(TOOLS / "esp-rom-elfs" / "*" / CHIPS[chip]["rom"])))
        if not rom:
            sys.exit(f"{CHIPS[chip]['rom']} not found: install ESP-IDF's tools")
        if not (work / f"{chip}_rom.dis").exists():
            shutil.copy(rom[-1], work / f"{chip}_rom.elf")
            (work / f"{chip}_rom.dis").write_text(sh([toolchain(chip) + "objdump", "-d", work / f"{chip}_rom.elf"]))


def simulate(work, chip, out, clip, *options):
    if chip == "esp32p4":
        args = [work / "riscv_sim", out / "target.elf", clip, *options]
    else:
        args = [work / "xtensa_sim", out / "target.elf", out / "target.dis", work / f"{chip}_rom.elf",
                work / f"{chip}_rom.dis", clip, "--chip", chip, *options]
    r = subprocess.run([str(a) for a in args], capture_output=True, text=True)
    if r.returncode:
        sys.exit(f"{clip}: {r.stderr}{r.stdout[-500:]}")
    return {k: int(v) for k, v in (line.split() for line in r.stdout.splitlines() if len(line.split()) == 2)}


def clip_path(name):
    path = CLIPS / f"{name}.flac"
    return path if path.exists() else pathlib.Path(name)


def print_profile(path, samples, top=24):
    """Cycles per sample by function, from the simulator's per-instruction file."""
    totals = {}
    for line in path.read_text().splitlines():
        field = line.split(None, 8)
        row = totals.setdefault(field[8].strip(), [0] * 6)
        for i in range(6):
            row[i] += int(field[1 + i])
    names = subprocess.run(["c++filt"], input="\n".join(totals), capture_output=True, text=True,
                           check=True).stdout.splitlines()
    whole = sum(v[1] for v in totals.values())
    print(f"{'share':>6} {'cyc/smp':>8} {'ins/smp':>8} {'wait/smp':>8} {'dmiss':>7} {'wrback':>7} {'imiss':>7}  function")
    for name, (hits, cyc, waits, dmiss, back, imiss) in sorted(zip(names, totals.values()), key=lambda r: -r[1][1])[:top]:
        print(f"{100 * cyc / whole:5.1f}% {cyc / samples:8.2f} {hits / samples:8.2f} {waits / samples:8.2f} "
              f"{dmiss:7d} {back:7d} {imiss:7d}  {name[:90]}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
    ap.add_argument("versions", nargs="*", default=["."])
    ap.add_argument("--chip", choices=CHIPS, default="esp32s3")
    ap.add_argument("--clip", action="append", help="clip_16bit (default), clip_24bit or a file")
    ap.add_argument("--memory", choices=MEMORY, action="append", help="frame buffer; default: psram")
    ap.add_argument("--chunk", default="0", help="input bytes per call, comma-separated; 0 (default): all")
    ap.add_argument("--crc", default="0,1", help="CRC checking off and on, comma-separated")
    ap.add_argument("--output-32bit", action="store_true")
    ap.add_argument("--frames", type=int, default=0, help="stop after this many frames")
    ap.add_argument("--define", action="append", default=[])
    ap.add_argument("--flags", default="", help="more compiler flags")
    ap.add_argument("--sim", default="", help='simulator options, e.g. "--dcache_kb 32"')
    ap.add_argument("--placements", type=int, help="average over this many code and heap placements\n"
                    "(default: 6 on the esp32, whose cache is small and shared by code and data, else 1)")
    ap.add_argument("--profile", action="store_true")
    ap.add_argument("--jobs", type=int, default=6)
    ap.add_argument("--work", type=pathlib.Path, default=HERE / "build")
    args = ap.parse_args()
    work, chip = args.work.resolve(), args.chip
    prepare(work, chip)
    memories = args.memory or ["psram"]
    placements = args.placements or (6 if chip == "esp32" and not args.profile else 1)
    outs = {(v, m): build(work, chip, v, m, args.define, args.flags.split(), placements=placements)
            for v in args.versions for m in memories}
    cases = [(m, c, int(k), int(e)) for m in memories for c in args.clip or ["clip_16bit"]
             for k in args.chunk.split(",") for e in args.crc.split(",")]

    def run(version, case, placement):
        memory, clip, chunk, crc = case
        out = outs[version, memory][placement]
        options = ["--arg0", chunk, "--arg3", crc + (2 if args.output_32bit else 0), "--arg4", args.frames,
                   "--arg5", placement * 3376, *args.sim.split()]
        if args.profile:
            options += ["--profile", out / f"profile_{pathlib.Path(clip).stem}_{chunk}_{crc}.txt"]
        return simulate(work, chip, out, clip_path(clip), *options)

    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        jobs = {(v, case): [pool.submit(run, v, case, k) for k in range(placements)]
                for v in args.versions for case in cases}

        def mean(key):
            """The mean over the placements, and each one's cycles."""
            each = [job.result() for job in jobs[key]]
            if chip == "esp32p4":
                each = [{**r, "cycles": r["instructions"]} for r in each]
            return {**each[0], "cycles": statistics.mean(r["cycles"] for r in each), "each": [r["cycles"] for r in each]}
        if chip == "esp32p4":  # no caches and an uncalibrated cycle count: compare instructions only
            print("SIMULATED esp32p4: INSTRUCTIONS per sample (no caches, no timing), decoder's internal + PSRAM bytes")
        else:
            print(f"SIMULATED {chip}: ms, cycles per sample, decoder's internal + PSRAM bytes")
        print(f"  {'':42s}" + "".join(f"{pathlib.Path(v).name or v:>46s}" for v in args.versions))
        for case in cases:
            memory, clip, chunk, crc = case
            row = f"  {memory:8s} {pathlib.Path(clip).stem[:16]:16s} {chunk or 'full':>5} crc {'on ' if crc else 'off'}   "
            base = mean((args.versions[0], case))
            for v in args.versions:
                r = mean((v, case))
                text = f"{r['cycles'] / r['samples']:.1f}"
                if chip != "esp32p4":
                    text = f"{r['cycles'] / CHIPS[chip]['mhz'] / 1000:.1f} {text}"
                if v != args.versions[0]:
                    text += f" ({100 * (r['cycles'] / base['cycles'] - 1):+.1f}%"
                    if placements > 1:  # the range over the placements
                        change = [100 * (a / b - 1) for a, b in zip(r["each"], base["each"])]
                        text += f" {min(change):+.0f}..{max(change):+.0f}"
                    text += ")"
                    text += " OUTPUT DIFFERS" if r["crc"] != base["crc"] else ""
                text += f" {r['dram_peak']}+{r['psram_peak']}" + (" LEAK" if r["leak"] else "")
                row += f"{text:>46s}"
            print(row)
        if args.profile:
            for v in args.versions:
                for memory, clip, chunk, crc in cases:
                    r = mean((v, (memory, clip, chunk, crc)))
                    print(f"\n{v} {memory} {clip} chunk {chunk or 'full'} crc {crc}: {r['cycles'] / r['samples']:.1f} cycles per sample")
                    print_profile(outs[v, memory][0] / f"profile_{pathlib.Path(clip).stem}_{chunk}_{crc}.txt", r["samples"])


if __name__ == "__main__":
    main()
