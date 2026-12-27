"""Make a copy of decode_benchmark's main/ check decoded frames against the reference decoder, for ab_build.sh."""
import pathlib
import shutil
import subprocess
import sys
import zlib

main, clips_dir = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
clips = sorted(clips_dir.glob("*.flac"))
header = "#include <cstddef>\n#include <cstdint>\nstruct Clip {\n    const char* name;\n    const uint8_t *start, *end;\n" \
         "    const uint32_t* crcs;\n    uint32_t frames;\n};\n"
table = ""
if "struct LpcFilter" not in (main / "../../../src/lpc.h").read_text():
    header += "#define OLD_LPC  // v0.5.2: only its LPC loops are run on their own\n"
for clip in clips:
    name = clip.stem
    shutil.copy(clip, main)
    block, channels, bits = (int(subprocess.check_output(["metaflac", f"--show-{what}", clip]))
                             for what in ("max-blocksize", "channels", "bps"))
    pcm = subprocess.check_output(["flac", "-s", "-d", "-c", "--force-raw-format", "--endian=little", "--sign=signed", clip])
    size = block * channels * ((bits + 7) // 8)
    crcs = [zlib.crc32(pcm[i:i + size]) for i in range(0, len(pcm), size)]
    header += "".join(f'extern const uint8_t {name}_{end}[] asm("_binary_{name}_flac_{end}");\n' for end in ("start", "end"))
    header += f"const uint32_t {name}_crcs[] = {{" + ", ".join(f"{c}U" for c in crcs) + "};\n"
    table += f'    {{"{name}", {name}_start, {name}_end, {name}_crcs, {len(crcs)}}},\n'
(main / "expected.h").write_text(header + "const Clip CLIPS[] = {\n" + table + "};\n")
shutil.copy(pathlib.Path(__file__).with_name("verify_main.cpp"), main / "main.cpp")
cmake = (main / "CMakeLists.txt").read_text()
for old, new in (('set(clips "clip_16bit.flac")', "set(clips " + " ".join(f'"{c.name}"' for c in clips) + ")"),
                 ("REQUIRES micro-flac esp_timer", 'PRIV_INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}/../../../src"\n'
                  "    REQUIRES micro-flac esp_timer esp_driver_gptimer esp_rom")):
    assert cmake.count(old) == 1, old
    cmake = cmake.replace(old, new)
(main / "CMakeLists.txt").write_text(cmake)
