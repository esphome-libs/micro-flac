#!/bin/bash
# Build the images of one board comparison: `main` (base) and the working tree (new), from copies
# that differ in nothing else. Opens no port. Needs ESP-IDF 5.5's environment.
#
#   ab_build.sh CONFIG     s3 | s3_internal | s3_24bit | s3_16mb | esp32 | esp32_internal | esp32_pad1..3 |
#                          p4 | p4_24bit | lpc_s3 | lpc_esp32 |
#                          s3_cases | p4_cases | esp32_cases | esp32_cases_pad1..3 |
#                          esp32_blocks | esp32_blocks_pad1..3 |
#                          esp32_verify | s3_verify | p4_verify | s3_encode | p4_encode
#
# s3_16mb is the benchmark as published, with both whole clips; the other S3 images fit 8 MB of flash.
# EXTRA="CONFIG_A=y CONFIG_B=n" adds settings; NAME names the image then, in place of CONFIG.
# BASE=commit compares with another commit. VARIANTS=release builds RELEASE (default v0.5.2) instead.
# Images go to ../build/board/CONFIG/{base,new,release}.
# The "cases" decode whole frames of every clip in ../build/clips (mono, 5.1, 32-bit, short blocks),
# the "blocks" those in ../build/clips_blocks (one clip at several block sizes).
# The "verify" images time nothing: they check the output of ../build/clips_verify (verify_main.cpp).
set -Eeuo pipefail
trap 'echo "ab_build.sh $*: failed at line $LINENO" >&2' ERR
config=${1:?usage: ab_build.sh CONFIG}
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
work=$here/../build/board/${NAME:-$config}
mkdir -p "$work"
work=$(cd "$work" && pwd)

app=decode_benchmark
target=esp32s3
defaults="sdkconfig.defaults"
options=()
variants="base new"
pad=0
case $config in
    s3) ;;
    s3_internal | s3_cases | s3_verify) ;;
    s3_24bit | s3_16mb) options=(-DBENCHMARK_INCLUDE_24BIT=ON) ;;
    esp32 | esp32_internal | esp32_cases | esp32_blocks | esp32_verify) target=esp32 ;;
    esp32_pad[1-3] | esp32_cases_pad[1-3] | esp32_blocks_pad[1-3]) target=esp32; pad=$((${config##*pad} * 4096)) ;;
    p4 | p4_24bit | p4_cases | p4_verify) target=esp32p4; defaults="$defaults;sdkconfig.defaults.esp32p4_rev1" ;;
    s3_encode) app=encode_benchmark ;;
    p4_encode) app=encode_benchmark; target=esp32p4; defaults="$defaults;sdkconfig.defaults.esp32p4_rev1" ;;
    lpc_s3) app=test_lpc_asm; variants=new ;;
    lpc_esp32) app=test_lpc_asm; target=esp32; variants=new ;;
    *) echo "unknown configuration $config" >&2; exit 2 ;;
esac
[[ $config == p4_24bit ]] && options=(-DBENCHMARK_INCLUDE_24BIT=ON)

for variant in ${VARIANTS:-$variants}; do
    # ESP-IDF names a component after its directory
    tree=$work/$variant/micro-flac
    mkdir -p "$tree"
    if [[ $variant != new ]]; then
        commit=${BASE:-main}
        [[ $variant == release ]] && commit=${RELEASE:-v0.5.2}
        git -C "$root" archive "$commit" | tar -x -C "$tree"
    else
        (cd "$root" && git ls-files -co --exclude-standard | grep -v '^lib/\|^tests/' | tar -c -T -) | tar -x -C "$tree"
    fi
    mkdir -p "$tree/lib/micro-ogg-demuxer"
    git -C "$root/lib/micro-ogg-demuxer" archive HEAD | tar -x -C "$tree/lib/micro-ogg-demuxer"
    # The LPC test compiles the windowed Rice loop's host test
    mkdir -p "$tree/tests" && cp -R "$root/tests/regression" "$tree/tests/"
    cd "$tree/examples/$app"
    these=$defaults
    if [[ $config == *_internal ]]; then
        printf 'CONFIG_MICRO_FLAC_PREFER_INTERNAL=y\n' > sdkconfig.internal
        these="$these;sdkconfig.internal"
    fi
    if [[ -n ${EXTRA:-} ]]; then
        tr ' ' '\n' <<< "$EXTRA" > sdkconfig.extra
        these="$these;sdkconfig.extra"
    fi
    if [[ $config == s3_24bit ]]; then
        # 8 MB of flash is too little for both whole clips: 14 s of the 24-bit one
        flac -s -f --until=0:14 -5 -o short.flac main/clip_24bit.flac
        mv short.flac main/clip_24bit.flac
    fi
    if [[ $app == decode_benchmark && $target == esp32s3 && $config != s3_16mb ]]; then
        # Fits 8 MB of flash
        printf 'CONFIG_ESPTOOLPY_FLASHSIZE_16MB=n\nCONFIG_ESPTOOLPY_FLASHSIZE_8MB=y\nCONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions_8mb.csv"\n' > sdkconfig.8mb
        printf 'nvs, data, nvs, 0x9000, 0x6000,\nphy_init, data, phy, 0xf000, 0x1000,\nfactory, app, factory, 0x10000, 0x7E0000,\n' > partitions_8mb.csv
        these="$these;sdkconfig.defaults.esp32s3;sdkconfig.8mb"
    fi
    if [[ $config == *_verify ]]; then
        python3 "$here/use_verify.py" main "$here/../build/clips_verify"
    fi
    if [[ $config == *_cases* || $config == *_blocks* ]]; then
        clips=clips
        [[ $config == *_blocks* ]] && clips=clips_blocks
        cp "$here/../build/$clips"/*.flac main/
        python3 "$here/use_cases.py" main
    fi
    if ((pad)); then
        # Another code placement: the ESP32's small cache makes one placement's result luck. A function
        # with a constant, as the linker puts those without one in a group of their own after the decoder
        {
            printf '#include <cstdio>\n__attribute__((noinline, used)) static void pad() {\n    __asm__ volatile("j 1f\\n.space %d\\n.balign 4\\n1:");\n    printf("Padding at %%p\\n", reinterpret_cast<void*>(&pad));\n}\n' "$pad"
            sed 's/^extern "C" void app_main(void) {/&\n    pad();/' main/main.cpp
        } > main/padded.cpp
        grep -q 'Padding at' main/padded.cpp
        mv main/padded.cpp main/main.cpp
    fi
    idf.py -B "$work/$variant/build" -DSDKCONFIG="$work/$variant/build/sdkconfig" -DSDKCONFIG_DEFAULTS="$these" \
        ${options[@]+"${options[@]}"} set-target "$target" build > "$work/$variant/build.log" 2>&1 ||
        { tail -20 "$work/$variant/build.log"; exit 1; }
    echo "$config $variant: $(grep 'binary size' "$work/$variant/build.log" | tail -1)"
done
