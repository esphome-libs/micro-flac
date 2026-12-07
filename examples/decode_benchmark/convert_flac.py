#!/usr/bin/env python3
"""
Convert a FLAC file to a C++ source file with an embedded byte array, plus a
header declaring it.

The data lives in its own translation unit so that the benchmark sources
include only the small header: tools that read every included line (cppcheck,
clang-include-cleaner) then skip the data file instead of the benchmarks.

Usage:
    python convert_flac.py -i input.flac -o output_base -v variable_name

Writes output_base.h and output_base.cpp.

Example:
    python convert_flac.py -i clip.flac -o main/test_audio_flac -v test_audio_flac_data
"""

import argparse
import os
import sys


def convert_flac(input_path: str, output_base: str, variable_name: str) -> None:
    """Write output_base.h (declarations) and output_base.cpp (the byte array)."""

    with open(input_path, 'rb') as f:
        data = f.read()

    file_size = len(data)
    if file_size == 0:
        # Checked before either output is opened, so an existing clip is left intact
        print(f"Error: Input file '{input_path}' is empty", file=sys.stderr)
        sys.exit(1)
    print(f"Input file: {input_path}")
    print(f"File size: {file_size} bytes ({file_size / 1024:.1f} KB)")

    source_name = os.path.basename(input_path)
    header_path = output_base + ".h"
    source_path = output_base + ".cpp"

    # The output matches clang-format, so the pre-commit hook leaves it unchanged.
    with open(header_path, 'w') as f:
        f.write(f"// Auto-generated from {source_name} by convert_flac.py; the data is in\n")
        f.write(f"// {os.path.basename(source_path)}\n\n")
        f.write("#pragma once\n\n")
        f.write("#include <cstdint>\n\n")
        f.write(f"extern const uint32_t {variable_name}_len;\n")
        f.write(f"extern const uint8_t {variable_name}[];\n")

    with open(source_path, 'w') as f:
        f.write(f"// Auto-generated from {source_name} by convert_flac.py\n")
        f.write(f"// Size: {file_size} bytes\n\n")
        # Including the header gives the const definitions below external linkage.
        f.write(f"#include \"{os.path.basename(header_path)}\"\n\n")
        f.write(f"const uint32_t {variable_name}_len = {file_size};\n\n")
        f.write(f"const uint8_t {variable_name}[] = {{\n")

        # 16 bytes per line; clang-format joins the closing brace to the last line
        bytes_per_line = 16
        for i in range(0, file_size, bytes_per_line):
            chunk = data[i:i + bytes_per_line]
            hex_values = ", ".join(f"0x{b:02x}" for b in chunk)
            if i + bytes_per_line < file_size:
                f.write(f"    {hex_values},\n")
            else:
                f.write(f"    {hex_values}}};\n")

    print(f"Output files: {header_path}, {source_path}")
    print("Conversion complete!")


def main():
    parser = argparse.ArgumentParser(
        description="Convert a FLAC file to a C++ source with an embedded byte array and its header"
    )
    parser.add_argument(
        "-i", "--input",
        required=True,
        help="Input FLAC file path"
    )
    parser.add_argument(
        "-o", "--output",
        required=True,
        help="Output path without extension; writes <output>.h and <output>.cpp"
    )
    parser.add_argument(
        "-v", "--variable",
        default="flac_data",
        help="Variable name for the byte array (default: flac_data)"
    )

    args = parser.parse_args()

    if not os.path.exists(args.input):
        print(f"Error: Input file '{args.input}' not found", file=sys.stderr)
        sys.exit(1)

    output_base = args.output
    for ext in (".h", ".cpp"):
        if output_base.endswith(ext):
            output_base = output_base[:-len(ext)]

    output_dir = os.path.dirname(output_base)
    if output_dir and not os.path.exists(output_dir):
        os.makedirs(output_dir)

    convert_flac(args.input, output_base, args.variable)


if __name__ == "__main__":
    main()
