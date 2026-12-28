#!/usr/bin/env bash
set -euo pipefail

# Native ARM64 SteamCMD + Box64 Native-Wrapped libsteam_api.so Launcher for Unturned Dedicated Server
UNTURNED_DIR="${UNTURNED_DIR:-$HOME/unturned_ds}"
STEAMCMD_ARM64="${STEAMCMD_ARM64:-$HOME/steamcmdarm/build/steamcmd}"
BOX64_BIN="${BOX64_BIN:-$HOME/box64/build/box64}"

# Optional auto-update before boot: AUTO_UPDATE=1 ./ServerHelper_ARM64.sh +InternetServer/MyServer
if [ "${AUTO_UPDATE:-0}" = "1" ]; then
    "$STEAMCMD_ARM64" +force_install_dir "$UNTURNED_DIR" +login anonymous +app_update 1110390 validate +quit
fi

export TERM=xterm

# Prefer our native ARM64 libsteam_api.so (libsteamcore + ARM64 GameNetworkingSockets)
# so 55 MB of x86_64 steamclient.so + libsteamwebrtc.so are never loaded/emulated.
export BOX64_PREFER_WRAPPED=1

# Verified deadlock-free Unity/Mono Dynarec settings on Oracle Ampere Neoverse-N1 (Box64 v0.4.5).
# Do NOT set BOX64_DYNAREC_SAFEFLAGS=0 (causes Mono thread deadlock during asset discovery).
export BOX64_DYNAREC_STRONGMEM="${BOX64_DYNAREC_STRONGMEM:-2}"
export BOX64_DYNAREC_BIGBLOCK="${BOX64_DYNAREC_BIGBLOCK:-0}"

cd "$UNTURNED_DIR"
exec "$BOX64_BIN" ./Unturned_Headless.x86_64 -batchmode -nographics "$@"
