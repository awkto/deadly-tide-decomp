#!/usr/bin/env bash
# make_motion_packs.sh - build 60 fps motion packs (STEM.M60) from your own Deadly Tide files.
#
#   tools/smooth/make_motion_packs.sh /path/to/game [all|missing|LEVEL01,LEVEL02] [auto|gpu|cpu]
#
# The release zips already carry everything: press F8 in the launcher, or run
# `deadlytide --make-packs all`. This script is for a source checkout (Linux, macOS): it builds the
# engine and rife-ncnn-vulkan with tools/smooth/rife-flow-dump.patch (once, into build/rife), then runs
# the engine's generator. A Vulkan GPU is used when there is one; otherwise it runs on the CPU (slow:
# roughly an hour per level on 8 cores). Packs land in GAME/smooth/.
#
# Needs: cmake, a C/C++ compiler, git, and the Vulkan headers + loader (Debian/Ubuntu: libvulkan-dev;
# macOS: the Vulkan SDK / MoltenVK). SDL3 is fetched by the engine build.
set -euo pipefail

DATA=${1:?usage: make_motion_packs.sh GAME_DIR [all|missing|LIST] [auto|gpu|cpu]}
LIST=${2:-missing}
ON=${3:-auto}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
RIFE_SHA=a7532fc3f9f8f008cd6eecd6f2ffe2a9698e0cf7
JOBS=$( (nproc || sysctl -n hw.ncpu) 2>/dev/null || echo 4)

if [ ! -x "$ROOT/build/rife/rife-ncnn-vulkan" ]; then
  echo "== building rife-ncnn-vulkan with the flow-dump patch"
  src="$ROOT/build/rife-src"
  rm -rf "$src" && git init -q "$src"
  git -C "$src" remote add origin https://github.com/nihui/rife-ncnn-vulkan.git
  git -C "$src" fetch -q --depth 1 origin "$RIFE_SHA"
  git -C "$src" checkout -q FETCH_HEAD
  git -C "$src" submodule update --init --recursive --depth 1
  git -C "$src" apply "$ROOT/tools/smooth/rife-flow-dump.patch"
  cmake -S "$src/src" -B "$src/build" -DCMAKE_BUILD_TYPE=Release -DCMAKE_POLICY_VERSION_MINIMUM=3.5 >/dev/null
  cmake --build "$src/build" -j "$JOBS"
  mkdir -p "$ROOT/build/rife"
  cp "$src/build/rife-ncnn-vulkan" "$ROOT/build/rife/"
  cp -r "$src/models/rife-v4.6" "$ROOT/build/rife/"
fi

if [ ! -x "$ROOT/build/native/deadlytide" ]; then
  echo "== building the engine"
  cmake -S "$ROOT/engine" -B "$ROOT/build/native" -DCMAKE_BUILD_TYPE=Release >/dev/null
  cmake --build "$ROOT/build/native" -j "$JOBS"
fi

echo "== building motion packs ($LIST, $ON) into $DATA/smooth"
DT_RIFE="$ROOT/build/rife" exec "$ROOT/build/native/deadlytide" --data "$DATA" --make-packs "$LIST" --packs-on "$ON"
