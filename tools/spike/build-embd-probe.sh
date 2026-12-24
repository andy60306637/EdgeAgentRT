#!/bin/sh
# Builds tools/spike/embd_probe.cpp for the board with the Yocto build's cross compiler, against
# the llama.cpp the image ships (headers from llama-cpp-dev, libraries from llama-cpp).
#   tools/spike/build-embd-probe.sh [OUT]   (default: embd_probe in the current directory)
# BUILD_DIR: the Yocto TMPDIR's parent (default /home/andy/proj/build-EdgeAgentRT).
set -eu
BUILD_DIR=${BUILD_DIR:-/home/andy/proj/build-EdgeAgentRT}
OUT=${1:-embd_probe}
W=$(ls -d "$BUILD_DIR"/tmp-glibc/work/*/llama-cpp/* | head -n 1)
BIN=$W/recipe-sysroot-native/usr/bin/aarch64-oe-linux
SRC=$(dirname "$0")/embd_probe.cpp
PATH=$BIN:$PATH "$BIN/aarch64-oe-linux-g++" --sysroot="$W/recipe-sysroot" -std=c++17 -O2 -Wall -Wextra \
  -march=armv8-a+crc -I"$W/packages-split/llama-cpp-dev/usr/include" "$SRC" \
  -L"$W/packages-split/llama-cpp/usr/lib" -lllama -lggml -lggml-base -Wl,--allow-shlib-undefined -o "$OUT"
"$BIN/aarch64-oe-linux-strip" "$OUT"
echo "built $OUT against llama.cpp $(basename "$W")"
