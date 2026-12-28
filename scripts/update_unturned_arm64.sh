#!/usr/bin/env bash
# Update Unturned Dedicated Server (AppID 1110390) natively on ARM64 and re-sync ~/unturned_native
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
STEAMCMD_ARM64="${STEAMCMD_ARM64:-$HOME/steamcmdarm/build/steamcmd}"
UNTURNED_DS_DIR="${UNTURNED_DS_DIR:-$HOME/unturned_ds}"
PREPARE_SCRIPT="${PREPARE_SCRIPT:-$SCRIPT_DIR/prepare_unturned_native.py}"
if [ ! -f "$PREPARE_SCRIPT" ]; then
    PREPARE_SCRIPT="$HOME/unity_arm_research/prepare_unturned_native.py"
fi

"$STEAMCMD_ARM64" \
    +force_install_dir "$UNTURNED_DS_DIR" \
    +login anonymous \
    +app_update 1110390 validate \
    +quit

python3 "$PREPARE_SCRIPT"
echo "Unturned Dedicated Server (Native ARM64) updated and synced."
