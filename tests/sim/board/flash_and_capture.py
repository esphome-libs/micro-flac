#!/usr/bin/env python3
"""Flash an image built by ab_build.sh and print its output until it says it is done.

Needs PORT, the board's serial port (ab_run.sh runs it):
  PORT=/dev/ttyUSB0 python3 flash_and_capture.py ../build/board/s3/base > base.txt
"""
import os
import pathlib
import subprocess
import sys
import time

import serial

DONE = ("Benchmark complete.", "ALL TESTS PASSED", "SOME TESTS FAILED")
LIMIT = 8 * 60  # seconds

port = os.environ["PORT"]
build = pathlib.Path(sys.argv[1]).resolve() / "build"
chip = next(line.split('"')[1] for line in (build / "sdkconfig").read_text().splitlines()
            if line.startswith("CONFIG_IDF_TARGET="))
subprocess.run([sys.executable, "-m", "esptool", "--chip", chip, "-p", port, "-b", "460800", "write_flash",
                "@flash_args"], cwd=build, check=True, stdout=sys.stderr)


def open_port():
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = port, 115200, 1
    s.dtr = s.rts = False  # asserting DTR would boot into download mode
    s.open()
    return s


s = open_port()
s.rts = True
time.sleep(0.1)
s.rts = False
end = time.time() + LIMIT
while time.time() < end:
    try:
        line = s.readline().decode(errors="replace").rstrip()
    except (serial.SerialException, OSError):  # USB-JTAG drops out across the reset
        time.sleep(0.3)
        try:
            s = open_port()
        except (serial.SerialException, OSError):
            pass
        continue
    if line:
        print(line, flush=True)
    if any(text in line for text in DONE):
        sys.exit("SOME TESTS FAILED" in line)
sys.exit("timed out")
