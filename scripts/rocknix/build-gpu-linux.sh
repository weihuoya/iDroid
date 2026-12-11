#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Builds the GPU host and reims-vgpu's host library for Linux arm64 (Rocknix).
# The headless host does not take --display; a Linux display backend is a later step.
# The sources are the ones scripts/gpu-sources.sh clones into work/src.
#
#   scripts/rocknix/build-gpu-linux.sh
#
# Output: build/rocknix-gpu/{bin,lib,include}
set -eu
cd "$(dirname "$0")/../.."
REPO=$(pwd)
SRC=${IDROID_GPU_SRC:-work/src}
RVG=$SRC/reims-vgpu
T=aarch64-unknown-linux-gnu
OUT=$REPO/build/rocknix-gpu

[ -d "$RVG/.git" ] || { echo "build-gpu-linux.sh: no $RVG (scripts/gpu-sources.sh)" >&2; exit 1; }
mkdir -p "$OUT/bin" "$OUT/lib" "$OUT/include"

(cd "$RVG" &&
  cargo rustc --release --target "$T" -p reims-vgpu-c --lib --crate-type cdylib \
    --no-default-features --features vulkan -- -C link-arg=-Wl,-soname,libreims_vgpu.so &&
  cargo build --release --target "$T" -p reims-vgpu-c -p reims-vgpu-vulkan \
    --no-default-features --features reims-vgpu-c/vulkan --bin reims-vgpu-compile)

cp "$RVG/target/$T/release/libreims_vgpu_c.so" "$OUT/lib/libreims_vgpu.so"
cp "$RVG/target/$T/release/reims-vgpu-compile" "$OUT/bin/"
cp "$RVG/crates/reims-vgpu-c/include/reims_vgpu.h" "$OUT/include/"

g++ -std=c++17 -O2 -g -Wall -Wextra -Wno-unused-parameter \
  -I "$OUT/include" \
  -I "$RVG/crates/reims-vgpu-graphics/include" \
  -I "$RVG/guest/kext/src" \
  -I "$REPO/kernel" \
  "$REPO/gpu/host/gpu-host.cpp" -o "$OUT/bin/gpu-host" \
  -L "$OUT/lib" -lreims_vgpu -lvulkan -ldl -lm -pthread \
  -Wl,-rpath,'$ORIGIN/../lib:$ORIGIN'

echo "built $OUT/bin/gpu-host"
