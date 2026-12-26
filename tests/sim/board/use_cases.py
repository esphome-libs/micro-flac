"""Make a copy of decode_benchmark's main/ decode whole frames of every other clip in it, for ab_build.sh."""
import pathlib
import re
import sys

main = pathlib.Path(sys.argv[1])
clips = sorted(p.stem for p in main.glob("*.flac") if not p.stem.startswith("clip_"))
source = (main / "main.cpp").read_text()


def replace(pattern, new):
    global source
    source, count = re.subn(pattern, lambda _: new, source, count=1, flags=re.S)
    assert count == 1, pattern


replace(r"extern const uint8_t clip_16bit_start.*?#endif\n", "".join(
    f'extern const uint8_t {c}_{end}[] asm("_binary_{c}_flac_{end}");\n' for c in clips for end in ("start", "end")))
replace(r"test_cases\[\] = \{.*?\n\};", 'test_cases[] = {{"Full frame", 0}};')
replace(r'    run_benchmark_suite\("16-bit / 48 kHz", clip.*?#endif\n', "".join(
    f'    run_benchmark_suite("case {c}", {c}_start, clip_size({c}_start, {c}_end));\n' for c in clips))
(main / "main.cpp").write_text(source)
cmake = (main / "CMakeLists.txt").read_text()
assert cmake.count('set(clips "clip_16bit.flac")') == 1
(main / "CMakeLists.txt").write_text(cmake.replace(
    'set(clips "clip_16bit.flac")', "set(clips " + " ".join(f'"{c}.flac"' for c in clips) + ")"))
