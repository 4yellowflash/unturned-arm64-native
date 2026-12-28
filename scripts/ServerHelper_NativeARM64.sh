#!/usr/bin/env bash
# 100% Native ARM64 Unturned Dedicated Server launcher (zero box64 / zero x86_64 emulation)
# Usage:
#   ./ServerHelper_NativeARM64.sh +InternetServer/MyServer
#   ./ServerHelper_NativeARM64.sh +LanServer/MyServer
set -euo pipefail

UNTURNED_NATIVE_DIR="${UNTURNED_NATIVE_DIR:-$HOME/unturned_native}"
UA_HOST_BIN="${UA_HOST_BIN:-$HOME/unity_arm_research/portmaster-unity/runtime/host/out/arm64/ua_host}"

export TERM="${TERM:-xterm}"
export UA_EGL_PBUFFER=1
export EGL_PLATFORM=surfaceless
export LIBGL_ALWAYS_SOFTWARE=1
export ANDROID_SLES_OUTPUT=none
export ANDROID_WINDOW_SIZE=64x64
export UA_TICK_HZ="${UA_TICK_HZ:-50}"
export UA_UNITY_PLATFORM=43
export UA_UNITY_BATCHMODE=1
export UA_MONO64_MANAGED="$UNTURNED_NATIVE_DIR/Managed"
export UA_UNITY_ARGS="-batchmode -nographics -ThreadedConsole $*"

exec "$UA_HOST_BIN" "$UNTURNED_NATIVE_DIR"
