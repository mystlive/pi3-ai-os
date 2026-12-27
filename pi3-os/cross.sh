#!/bin/bash
set -eu
here=$(cd "$(dirname "$0")"; pwd)
: "${OUT:=/work/o}" "${ASSETS:=/work/assets}" "${JOBS:=10}"
cc="$OUT/host/bin/aarch64-linux-gcc"
test -x "$cc"
cmake -G Ninja -S "${PI3_RUNTIME_SOURCE:-$here/runtime}" -B "$OUT/pi3-runtime" \
  -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
  -DCMAKE_C_COMPILER="$cc" -DCMAKE_CXX_COMPILER="$OUT/host/bin/aarch64-linux-g++" \
  -DCMAKE_STRIP="$OUT/host/bin/aarch64-linux-strip" \
  -DLLAMA_SRC="$ASSETS/llama" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_EXE_LINKER_FLAGS="-Wl,--gc-sections" -DCMAKE_INSTALL_PREFIX=/usr
cmake --build "$OUT/pi3-runtime" -j "$JOBS" --target aid controld ai-shell supervisor
