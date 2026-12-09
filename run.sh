#!/usr/bin/env sh
# Starts Dibs (Termux or Linux). Builds it first when the program is missing or the source changed.
#   ./run.sh                 interactive start
#   ./run.sh --local         any Dibs option works, they are passed straight through
#   ./run.sh --rebuild       force a rebuild, then start
set -e

DIR=$(cd "$(dirname "$0")" && pwd)
BUILD="$DIR/build"
BIN="$BUILD/dibs"

force=0
args=""
for a in "$@"; do
    if [ "$a" = "--rebuild" ]; then force=1; else args="$args $a"; fi
done

need_build=$force
[ -x "$BIN" ] || need_build=1
if [ "$need_build" = 0 ] && [ -n "$(find "$DIR/src" "$DIR/CMakeLists.txt" -newer "$BIN" -print -quit 2>/dev/null)" ]; then
    need_build=1
fi

if [ "$need_build" = 1 ]; then
    missing=""
    command -v cmake >/dev/null 2>&1 || missing="$missing cmake"
    command -v c++ >/dev/null 2>&1 || command -v clang++ >/dev/null 2>&1 || command -v g++ >/dev/null 2>&1 || missing="$missing compiler"
    if [ -n "$missing" ]; then
        echo "[run.sh] Missing:$missing"
        if [ -n "$TERMUX_VERSION" ] || [ -d /data/data/com.termux ]; then
            echo "[run.sh] Termux: pkg install cmake clang nlohmann-json openssl libbrotli zlib"
        else
            echo "[run.sh] Debian/Ubuntu: sudo apt install cmake g++ nlohmann-json3-dev libssl-dev libbrotli-dev zlib1g-dev"
        fi
        exit 1
    fi
    echo "[run.sh] Building Dibs (the first build takes a few minutes)..."
    mkdir -p "$BUILD"
    cmake -S "$DIR" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release
    cmake --build "$BUILD" -j"$(nproc 2>/dev/null || echo 1)"
fi

cd "$BUILD"
# shellcheck disable=SC2086
exec "$BIN" $args
