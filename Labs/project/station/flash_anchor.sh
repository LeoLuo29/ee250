#!/usr/bin/env bash
# Build and flash ONE anchor with its own ID.
#
#   ./flash_anchor.sh <anchor-id> <serial-port> [more idf.py actions]
#   e.g.  ./flash_anchor.sh 2 /dev/cu.usbserial-110 monitor
#
# Each anchor gets its own build folder (build/anchorN) and sdkconfig, made
# from sdkconfig.defaults + anchors/anchorN.defaults. Run it in a terminal
# where ESP-IDF is already activated (idf.py on PATH).

set -euo pipefail

usage="usage: $0 <anchor-id> <serial-port> [monitor|other idf.py actions]"
ID="${1:?$usage}"
PORT="${2:?$usage}"
shift 2

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ANCHOR_DEFAULTS="$DIR/anchors/anchor$ID.defaults"
BUILD="$DIR/build/anchor$ID"

if [[ ! -f "$ANCHOR_DEFAULTS" ]]; then
    echo "No $ANCHOR_DEFAULTS. Create it (copy anchor0.defaults, change the ID)." >&2
    exit 1
fi
# idf.py is on PATH with the classic export.sh, but the EIM installer's
# activate script defines it as a shell function/alias, which a script can't
# see. Then run it directly from the exported IDF_PATH / IDF_PYTHON_ENV_PATH.
if command -v idf.py >/dev/null 2>&1 && [[ "$(type -t idf.py)" == "file" ]]; then
    IDF=(idf.py)
elif [[ -n "${IDF_PATH:-}" && -f "$IDF_PATH/tools/idf.py" ]]; then
    PY="${IDF_PYTHON_ENV_PATH:+$IDF_PYTHON_ENV_PATH/bin/python}"
    [[ -x "$PY" ]] || PY="$(command -v python3)"
    IDF=("$PY" "$IDF_PATH/tools/idf.py")
else
    echo "idf.py not found. Activate ESP-IDF in this terminal first." >&2
    exit 1
fi

# ESP-IDF only applies *.defaults when it creates a new sdkconfig. If the
# defaults changed since this anchor's sdkconfig was made, start it fresh.
# (This discards menuconfig edits made in build/anchorN; put lasting settings
# in the .defaults files instead.)
if [[ -f "$BUILD/sdkconfig" ]] &&
   [[ "$ANCHOR_DEFAULTS" -nt "$BUILD/sdkconfig" || "$DIR/sdkconfig.defaults" -nt "$BUILD/sdkconfig" ]]; then
    echo "Defaults changed: regenerating $BUILD/sdkconfig"
    rm -f "$BUILD/sdkconfig"
fi

"${IDF[@]}" -C "$DIR" -B "$BUILD" \
    -D IDF_TARGET=esp32s3 \
    -D SDKCONFIG="$BUILD/sdkconfig" \
    -D SDKCONFIG_DEFAULTS="$DIR/sdkconfig.defaults;$ANCHOR_DEFAULTS" \
    -p "$PORT" flash "$@"
