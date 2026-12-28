#!/usr/bin/env bash
# Native ARM64 Unturned Dedicated Server launcher (Unity/Mono/PhysX/Steamworks 100% native ARM64)
# Usage:
#   ./ServerHelper_NativeARM64.sh +InternetServer/MyServer
#   ./ServerHelper_NativeARM64.sh +LanServer/MyServer
#
# Optional environment variables:
#   UA_BATTLEYE_BRIDGE=1      Enable optional BattlEye via lightweight box64 sidecar (default: 0)
#   STEAM_API_DEBUG=1         Enable verbose Steamworks/GNS/P2P/BattlEye debug logs (default: 0)
#   STEAM_ICE_PORT_RANGE=a-b  Override Server Code ICE UDP port range (default: game_port+1..game_port+2)
#   STEAM_TURN_SERVER=...     Optional custom TURN relay (e.g. turn:host:3478) for zero-port-forwarding Server Codes
#   STEAM_TURN_USER=...       Optional TURN username
#   STEAM_TURN_PASS=...       Optional TURN password
#   STEAM_STUN_SERVERS=...    Optional custom comma-separated STUN server list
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
export UA_BATTLEYE_BRIDGE="${UA_BATTLEYE_BRIDGE:-0}"
export UA_BE_SIDECAR_BIN="${UA_BE_SIDECAR_BIN:-$UNTURNED_NATIVE_DIR/bin/beserver_sidecar_x64}"
export UA_BOX64_BIN="${UA_BOX64_BIN:-$HOME/box64/build/box64}"

# Save & restore terminal settings on exit so Mono's -ThreadedConsole doesn't leave typed text invisible
ORIG_STTY=""
if [ -t 0 ]; then
    ORIG_STTY="$(stty -g 2>/dev/null || true)"
fi
restore_tty() {
    if [ -n "$ORIG_STTY" ]; then
        stty "$ORIG_STTY" 2>/dev/null || stty sane 2>/dev/null || true
    elif [ -t 0 ]; then
        stty sane 2>/dev/null || true
    fi
}
trap restore_tty EXIT

"$UA_HOST_BIN" "$UNTURNED_NATIVE_DIR"
