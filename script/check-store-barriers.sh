#!/bin/bash

# Check that every store in the Xtensa assembly has STORE_BARRIER on the next line
# (src/xtensa/lpc_xtensa.h). No test can: a missing one only corrupts audio on
# old ESP32s with PSRAM, when an interrupt comes in at the wrong moment.
#
# Usage: check-store-barriers.sh [file.S ...]   (paths from the repository root; default: src/xtensa/*.S)

set -e

cd "$(dirname "$0")/.."

if [ $# -eq 0 ]; then
    set -- src/xtensa/*.S
fi

awk '
    function report() {
        if (store != "") {
            print store ": store without STORE_BARRIER"
            bad = 1
        }
        store = ""
    }
    FNR == 1 { report() }
    { sub(/^[ \t]*[^ \t:]+:/, "") }  # A label on the same line, in a macro or not
    store != "" && $1 == "STORE_BARRIER" { store = ""; next }
    { report() }
    tolower($1) ~ /^_?s(8|16|32)[a-z0-9]*(\.n)?$/ { store = FILENAME ":" FNR }
    END { report(); exit bad }
' "$@"
