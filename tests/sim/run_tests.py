#!/usr/bin/env python3
"""Run tests on the code as compiled for an Xtensa chip, in the simulator. See README.md.

  run_tests.py [--chip esp32] [--streams 60]
"""
import argparse
import concurrent.futures
import pathlib
import sys
import tempfile

import run_sim as sim

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawTextHelpFormatter)
ap.add_argument("--chip", choices=["esp32s3", "esp32"], default="esp32s3")
ap.add_argument("--streams", type=int, default=60, help="random streams for each of 4 seeds")
ap.add_argument("--work", type=pathlib.Path, default=sim.HERE / "build")
args = ap.parse_args()
work = args.work.resolve()
sim.prepare(work, args.chip)
out = sim.build(work, args.chip, ".", "psram", [], [], main="tests_main.cpp")[0]
runs = {"LPC assembly": (0, 0), "windowed Rice loop": (1, 0),
        **{f"random streams, seed {seed}": (2, seed) for seed in range(1, 5)}}
with tempfile.NamedTemporaryFile() as unused_clip, concurrent.futures.ThreadPoolExecutor(6) as pool:
    unused_clip.write(b"-")
    unused_clip.flush()
    jobs = {name: pool.submit(sim.simulate, work, args.chip, out, unused_clip.name, "--arg0", test, "--arg3",
                              args.streams, "--arg4", seed) for name, (test, seed) in runs.items()}
    failed = 0
    for name, job in jobs.items():
        r = job.result()
        ok = r["failed"] == 0 and r["lines"] > 0
        failed += not ok
        print(f"{args.chip}: {name}: {'passed' if ok else 'FAILED'} ({r['lines']} lines of output)")
sys.exit(failed != 0)
