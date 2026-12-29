#!/usr/bin/env bash
# One-command installer for Native ARM64 Unturned Dedicated Server (Ubuntu 24.04 aarch64)
#
# Usage:
#   curl -fsSL https://raw.githubusercontent.com/4yellowflash/unturned-arm64-native/main/install.sh | bash
#   ./install.sh [--dir ~/unturned] [--tag v0.4.0] [--with-battleye] [--skip-apt] [--skip-game]
set -euo pipefail

REPO="4yellowflash/unturned-arm64-native"
RELEASE_TAG="${RELEASE_TAG:-v0.4.0}"
INSTALL_DIR="${INSTALL_DIR:-$HOME/unturned}"
WITH_BATTLEYE=0
SKIP_APT=0
SKIP_GAME=0

UNITY_VERSION="2022.3.62f3"
UNITY_CHANGESET="96770f904ca7"
UNITY_PKG_URL="https://download.unity3d.com/download_unity/${UNITY_CHANGESET}/MacEditorTargetInstaller/UnitySetup-Android-Support-for-Editor-${UNITY_VERSION}.pkg"

while [ "$#" -gt 0 ]; do
    case "$1" in
        --dir)            INSTALL_DIR="$2"; shift 2 ;;
        --tag)            RELEASE_TAG="$2"; shift 2 ;;
        --with-battleye)  WITH_BATTLEYE=1; shift ;;
        --skip-apt)       SKIP_APT=1; shift ;;
        --skip-game)      SKIP_GAME=1; shift ;;
        -h|--help)
            sed -n '2,8p' "$0"
            exit 0
            ;;
        *)
            echo "Unknown option: $1" >&2
            exit 1
            ;;
    esac
done

info()  { printf '\033[1;36m[install]\033[0m %s\n' "$*"; }
warn()  { printf '\033[1;33m[warning]\033[0m %s\n' "$*"; }
error() { printf '\033[1;31m[error]\033[0m %s\n' "$*" >&2; exit 1; }

# 1. Verify architecture
ARCH="$(uname -m)"
if [ "$ARCH" != "aarch64" ] && [ "$ARCH" != "arm64" ]; then
    error "This installer targets ARM64 (aarch64) Linux; detected: $ARCH"
fi

info "Installing Native ARM64 Unturned Dedicated Server into: $INSTALL_DIR"
info "Release tag: $RELEASE_TAG"

# 2. Install runtime dependencies (Ubuntu 24.04 / Debian ARM64)
if [ "$SKIP_APT" -eq 0 ]; then
    if command -v apt-get >/dev/null 2>&1; then
        SUDO=""
        if [ "$(id -u)" -ne 0 ] && command -v sudo >/dev/null 2>&1; then
            SUDO="sudo"
        fi
        info "Installing runtime packages via apt-get..."
        $SUDO apt-get update -qq
        # Handle Ubuntu 24.04 t64 transition package names gracefully
        PROTOBUF_PKG="libprotobuf32t64"
        if ! apt-cache show "$PROTOBUF_PKG" >/dev/null 2>&1; then
            PROTOBUF_PKG="libprotobuf32"
        fi
        $SUDO apt-get install -y \
            curl ca-certificates python3 p7zip-full cpio gzip \
            libsdl2-2.0-0 libegl1 libgles2 libgl1-mesa-dri libgbm1 \
            libssl3 libcurl4 zlib1g liblzma5 libzstd1 "$PROTOBUF_PKG"
    else
        warn "apt-get not found; make sure SDL2, Mesa EGL/GLES2, OpenSSL 3, libcurl4, libprotobuf32, python3, 7z, and cpio are installed."
    fi
fi

mkdir -p "$INSTALL_DIR"/{prebuilt,unity_player,server,native,scripts}
TMP_WORK="$(mktemp -d)"
cleanup() { rm -rf "$TMP_WORK"; }
trap cleanup EXIT

# 3. Download & verify prebuilt open-source ARM64 tarball from GitHub Releases
TAR_NAME="unturned-arm64-prebuilt-${RELEASE_TAG}-ubuntu24.04-aarch64.tar.gz"
TAR_URL="https://github.com/${REPO}/releases/download/${RELEASE_TAG}/${TAR_NAME}"
SUM_URL="https://github.com/${REPO}/releases/download/${RELEASE_TAG}/SHA256SUMS.txt"

info "Downloading prebuilt open-source ARM64 binaries (${TAR_NAME})..."
curl -fL --progress-bar -o "$TMP_WORK/$TAR_NAME" "$TAR_URL"
curl -fsSL -o "$TMP_WORK/SHA256SUMS.txt" "$SUM_URL"

info "Verifying SHA256 checksum..."
(cd "$TMP_WORK" && sha256sum -c SHA256SUMS.txt)

tar -xzf "$TMP_WORK/$TAR_NAME" -C "$INSTALL_DIR/prebuilt"
chmod +x "$INSTALL_DIR/prebuilt/bin/"*

# 4. Fetch helper scripts (prefer local repo if running from a checkout, otherwise GitHub raw)
SCRIPT_DIR=""
if [ -n "${BASH_SOURCE[0]:-}" ] && [ -f "${BASH_SOURCE[0]}" ]; then
    SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
fi

fetch_repo_file() {
    local rel="$1" dst="$2"
    if [ -n "$SCRIPT_DIR" ] && [ -f "$SCRIPT_DIR/$rel" ]; then
        cp "$SCRIPT_DIR/$rel" "$dst"
    else
        curl -fsSL "https://raw.githubusercontent.com/${REPO}/main/${rel}" -o "$dst"
    fi
}

info "Installing launcher and preparation scripts..."
fetch_repo_file "scripts/prepare_unturned_native.py" "$INSTALL_DIR/scripts/prepare_unturned_native.py"
fetch_repo_file "scripts/ServerHelper_NativeARM64.sh" "$INSTALL_DIR/server/ServerHelper_NativeARM64.sh"
chmod +x "$INSTALL_DIR/scripts/prepare_unturned_native.py" "$INSTALL_DIR/server/ServerHelper_NativeARM64.sh"

# 5. Download & extract official Unity 2022.3.62f3 AndroidPlayer files directly from Unity's CDN
if [ -f "$INSTALL_DIR/unity_player/Variations/il2cpp/Release/Libs/arm64-v8a/libunity.so" ]; then
    info "Unity ${UNITY_VERSION} AndroidPlayer files already present; skipping download."
else
    info "Downloading official Unity ${UNITY_VERSION} Android Build Support from Unity CDN (~646 MB)..."
    curl -fL --progress-bar -o "$TMP_WORK/unity_android.pkg" "$UNITY_PKG_URL"

    info "Extracting required Unity ${UNITY_VERSION} runtime files..."
    mkdir -p "$TMP_WORK/pkg" "$TMP_WORK/unpacked"
    7z x -y -o"$TMP_WORK/pkg" "$TMP_WORK/unity_android.pkg" >/dev/null
    PAYLOAD="$(find "$TMP_WORK/pkg" -type f -name "Payload" | head -n 1)"
    [ -n "$PAYLOAD" ] || error "Could not locate Payload inside Unity Android Support package"

    (cd "$TMP_WORK/unpacked" && gzip -dc "$PAYLOAD" | cpio -id --quiet --no-absolute-filenames \
        "*Variations/il2cpp/Release/Libs/arm64-v8a/libunity.so" \
        "*Variations/il2cpp/Release/Libs/arm64-v8a/libmain.so" \
        "*Variations/il2cpp/Managed/*.dll" \
        "*Data/unity default resources")

    VAR_DIR="$(find "$TMP_WORK/unpacked" -type d -name "Variations" | head -n 1)"
    [ -n "$VAR_DIR" ] || error "Failed to extract Variations/ from Unity Payload"
    PLAYER_ROOT="$(dirname "$VAR_DIR")"
    rm -rf "$INSTALL_DIR/unity_player/Variations" "$INSTALL_DIR/unity_player/Data"
    mv "$PLAYER_ROOT/Variations" "$INSTALL_DIR/unity_player/"
    mv "$PLAYER_ROOT/Data" "$INSTALL_DIR/unity_player/"
    info "Extracted Unity ${UNITY_VERSION} AndroidPlayer files OK."
fi

# 6. Download Unturned Dedicated Server (AppID 1110390) via native ARM64 steamcmd
if [ "$SKIP_GAME" -eq 0 ]; then
    info "Downloading Unturned Dedicated Server (AppID 1110390) natively via steamcmd-arm64..."
    "$INSTALL_DIR/prebuilt/bin/steamcmd" \
        +force_install_dir "$INSTALL_DIR/server" \
        +login anonymous \
        +app_update 1110390 validate \
        +quit
else
    info "Skipping Unturned game download (--skip-game)."
fi

# 7. Assemble native ARM64 runtime directory
if [ -d "$INSTALL_DIR/server/Unturned_Headless_Data" ]; then
    info "Preparing native ARM64 runtime ($INSTALL_DIR/native)..."
    UNTURNED_DS_DIR="$INSTALL_DIR/server" \
    UNTURNED_NATIVE_DIR="$INSTALL_DIR/native" \
    UNITY_ANDROID_PLAYER_DIR="$INSTALL_DIR/unity_player" \
    PREBUILT_DIR="$INSTALL_DIR/prebuilt" \
        python3 "$INSTALL_DIR/scripts/prepare_unturned_native.py"
else
    warn "$INSTALL_DIR/server/Unturned_Headless_Data not found (skipped prepare step)."
fi

# 8. Generate convenient start.sh and update.sh wrappers
cat > "$INSTALL_DIR/start.sh" <<EOF
#!/usr/bin/env bash
set -euo pipefail
export UNTURNED_NATIVE_DIR="${INSTALL_DIR}/native"
export UA_HOST_BIN="${INSTALL_DIR}/native/bin/ua_host"
export UA_BATTLEYE_BRIDGE="\${UA_BATTLEYE_BRIDGE:-${WITH_BATTLEYE}}"
cd "${INSTALL_DIR}/server"
if [ "\$#" -gt 0 ]; then
    exec ./ServerHelper_NativeARM64.sh "\$@"
else
    exec ./ServerHelper_NativeARM64.sh +InternetServer/MyServer
fi
EOF
chmod +x "$INSTALL_DIR/start.sh"

cat > "$INSTALL_DIR/update.sh" <<EOF
#!/usr/bin/env bash
set -euo pipefail
"${INSTALL_DIR}/prebuilt/bin/steamcmd" \\
    +force_install_dir "${INSTALL_DIR}/server" \\
    +login anonymous \\
    +app_update 1110390 validate \\
    +quit
UNTURNED_DS_DIR="${INSTALL_DIR}/server" \\
UNTURNED_NATIVE_DIR="${INSTALL_DIR}/native" \\
UNITY_ANDROID_PLAYER_DIR="${INSTALL_DIR}/unity_player" \\
PREBUILT_DIR="${INSTALL_DIR}/prebuilt" \\
    python3 "${INSTALL_DIR}/scripts/prepare_unturned_native.py"
echo "Unturned Dedicated Server (Native ARM64) updated and synced."
EOF
chmod +x "$INSTALL_DIR/update.sh"

echo ""
printf '\033[1;32m=== Native ARM64 Unturned Dedicated Server Installed! ===\033[0m\n'
echo "Install directory: $INSTALL_DIR"
echo ""
echo "Next steps:"
echo "  1. First run to generate Servers/MyServer/Config.txt (then type 'shutdown'):"
echo "       $INSTALL_DIR/start.sh +InternetServer/MyServer"
echo "  2. Edit $INSTALL_DIR/server/Servers/MyServer/Config.txt:"
echo "       - Set Login_Token (GSLT for AppID 304930 from steamcommunity.com/dev/managegameservers)"
echo "       - VAC_Secure True is supported natively on ARM64"
if [ "$WITH_BATTLEYE" -eq 1 ]; then
echo "       - BattlEye_Secure True (requires box64 installed on PATH or at \$HOME/box64/build/box64)"
else
echo "       - Set BattlEye_Secure False for 100% pure ARM64 (or pass UA_BATTLEYE_BRIDGE=1 with box64 installed)"
fi
echo "  3. Open UDP ports 27015-27016 in your firewall (or configure STEAM_TURN_SERVER for Server Codes)."
echo "  4. Update Unturned anytime with:"
echo "       $INSTALL_DIR/update.sh"
