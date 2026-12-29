# Unturned Dedicated Server — Native ARM64 (`aarch64`)

Run a headless **Unturned Dedicated Server** (`AppID 1110390`, Unity `2022.3.62f3`) **natively on ARM64 (`aarch64`) Linux** with **zero x86_64 emulation** for the game engine, Mono JIT, PhysX, Steamworks, VAC, Workshop, Skins, Server Codes, and RocketMod — plus an **optional, opt-in BattlEye `box64` sidecar bridge** (`UA_BATTLEYE_BRIDGE=1`) if you want BattlEye anti-cheat enabled on a public server.

> **Downloading Unturned game files on ARM64 without `box64`:**
> Use our companion project **[steamcmd-arm64](https://github.com/4yellowflash/steamcmd-arm64)** to download and update Unturned Dedicated Server (`AppID 1110390`) natively on ARM64 instead of running x86 SteamCMD under `box86`/`box64` — or supply an existing `~/unturned_ds` directory downloaded however you prefer.

## Measured Performance (Oracle Cloud Ampere Neoverse-N1, 4 vCPU / 24 GB RAM)

| Metric | Full `Box64` (`STRONGMEM=1 BIGBLOCK=0`) | Native ARM64 (`UA_BATTLEYE_BRIDGE=0`) | Native ARM64 + Optional BattlEye Sidecar (`UA_BATTLEYE_BRIDGE=1`) |
| --- | --- | --- | --- |
| x86_64 emulation | Full (`UnityPlayer.so`, Mono, PhysX, Steamworks, BE) | **0%** | **Only `BEServer_x64.so`** (isolated sidecar: `~0.1%` of 1 core, `~26–29 MB` RAM, 1 thread) |
| Vanilla asset load (6,114 assets) | `23.2 – 23.8s` | **`11.8s` (~2× faster)** | **`11.8s`** |
| Cold boot to `Loading level: 100%` (PEI) | `~31s` | **`19.1s`** | **`21.1s`** |
| Idle / Peak RAM (RSS, PEI) | `~1,346 MiB` | **`1,015 MiB` idle / `1,061 MiB` peak** | **`~1,041 MiB` idle** (`ua_host` + `26 MiB` BE sidecar) |
| Idle CPU (50 Hz tick) | Higher (double JIT + `STRONGMEM=1`) | **`9.2% – 9.6%` of 1 core** (`~2.4%` of 4-core VM) | **`9.9%` `ua_host` + `0.1%` BE sidecar** |

## Architecture & Transparency

The entire game server runs as an ordinary native glibc ARM64 Linux process (no Android container / no Waydroid):

1. **Unity Engine (`libunity.so`) — 100% Native ARM64:** Uses Unity's official `2022.3.62f3` `arm64-v8a` `libunity.so` hosted by a patched [`portmaster-unity`](https://github.com/wild1walker/portmaster-unity) (`ua_host`) shim with two 4-byte patches applied by [scripts/prepare_unturned_native.py](scripts/prepare_unturned_native.py) (headless `CustomRenderTextureManager::Update` guard + cross-platform `.masterbundle` loader) and Mesa `EGL_PLATFORM=surfaceless`.
2. **Game Logic & RocketMod (Mono) — 100% Native ARM64:** Unmodified Unturned C# DLLs (`Assembly-CSharp.dll`, `SDG.*.dll`, and RocketMod plugins) are JIT-compiled straight to ARM64 machine code by native glibc ARM64 [`Unity-Technologies/mono`](https://github.com/Unity-Technologies/mono) (`unity-2022.3-mbe`).
3. **Steamworks (`libsteam_api.so`) — 100% Native ARM64:** Clean-room native ARM64 `libsteam_api.so` ([src/steamapi/steam_api.cpp](src/steamapi/steam_api.cpp)) built on [`libsteamcore`](https://github.com/4yellowflash/steamcmd-arm64) + [`ValveSoftware/GameNetworkingSockets`](https://github.com/ValveSoftware/GameNetworkingSockets):
   - Persistent GSLT GameServer logon (`EMsg 5559`) + auto-reconnect on Steam CM drops (with clean `EMsg 757` `LoggedInElsewhere` detection so duplicate GSLTs don't loop)
   - **Real Steam VAC (`VAC_Secure True`):** Negotiates Valve's `CMsgGSServerType(908)` + `CMsgGSStatusReply(774)` (`is_secure=1`), fires `GSPolicyResponse_t`, and advertises real VAC-secured status in `BSecure()` and `A2S_INFO`
   - Real Valve-signed Ed25519 Steam Datagram Certificates (`EMsg 5621/5622`)
   - Real Steam client auth ticket validation (`ClientAuthList` / `ClientTicketAuthComplete`)
   - **Server Codes (`EMsg 5434` P2P ICE + Optional Custom TURN Relay):** Supports joining by Steam Server Code via Steam CM rendezvous signaling + native ICE (and optional custom TURN relay for zero-port-forwarding hosting — see below)
   - Full `ISteamInventory` deserialization (`DeserializeResult` / `CheckResultSteamID` / `GetResultItems` / `GetResultItemProperty` with HMAC-SHA1 verification & Valve Binary KeyValues parsing so Steam skins/cosmetics work)
   - A2S_INFO / A2S_PLAYER / A2S_RULES UDP query responder (visible in the public Unturned server browser when `Login_Token` + UDP ports are configured)
   - Isolated anonymous-CM Steam Workshop downloader with child dependency resolution, atomic `.steam_ugc_meta` caching, accurate `time_updated` matching, and update monitoring
   - Quiet console by default (enable verbose diagnostics anytime with `STEAM_API_DEBUG=1`) and automatic terminal echo (`stty`) restore on server shutdown
4. **BattlEye Anti-Cheat (Optional `box64` Sidecar — Disabled by Default):**
   - **Full disclosure:** BattlEye's `BattlEye/BEServer_x64.so` (~331 KB) is closed-source and x86_64-only, so it cannot run natively on ARM64.
   - By default (`UA_BATTLEYE_BRIDGE=0`), BattlEye is disabled (`BattlEye_Secure False`) and **zero `box64`** is used.
   - If you want BattlEye enabled (`BattlEye_Secure True`), [battleye-bridge/](battleye-bridge/) provides a tiny `libdl.so.2` shim + isolated x86_64 sidecar (`beserver_sidecar_x64`) that runs **only** unmodified `BEServer_x64.so` under `box64` over a Unix socket RPC bridge (`~0.1%` of 1 core CPU, `~26–29 MB` RAM, 0 orphans on exit) while keeping Unity, Mono, PhysX, and Steamworks 100% native ARM64.

---

## Server Codes & Custom TURN Relay (Zero-Port-Forwarding Option)

Unturned Server Codes (`Connect Directly` by 64-bit Server Code) work via Steam CM rendezvous (`EMsg 5434`) + `GameNetworkingSockets` ICE:

- **Default behavior (no TURN configured):**
  - Open-source `GameNetworkingSockets` does not include Valve's proprietary Steam Datagram Relay (SDR) servers, so **Server Codes will not work out of the box** without a TURN relay (a yellow `[WARNING]` is printed next to Unturned's `Server Code:` banner to make this clear).
  - Direct IP connections (`Port` / `Port+1`, e.g. `27015–27016`) and the public server browser work normally without TURN.
- **Zero-port-forwarding mode (Custom TURN Relay — Recommended for Server Codes):**
  - Supply **your own TURN relay** (such as self-hosted [`coturn`](https://github.com/coturn/coturn) or Cloudflare Calls TURN) via environment variables:
    ```bash
    STEAM_TURN_SERVER="turn:your-turn.example.com:3478" \
    STEAM_TURN_USER="your_username" \
    STEAM_TURN_PASS="your_password" \
      ./ServerHelper_NativeARM64.sh +InternetServer/MyServer
    ```
  - When `STEAM_TURN_SERVER` is set, `libsteam_api.so` automatically enables `P2P_Transport_ICE_Enable_Relay` and configures `P2P_TURN_ServerList` / `P2P_TURN_UserList` / `P2P_TURN_PassList` in `GameNetworkingSockets` (comma-separated lists are supported; optional `STEAM_STUN_SERVERS` overrides the default Google/Cloudflare STUN list). Both the server and players then connect outbound through the TURN relay without needing inbound port forwarding.
- **Optional direct-ICE port mode (if you already have open UDP ports and don't want a TURN relay):**
  - Set `STEAM_ICE_PORT_RANGE=27016-27017` (matching open UDP ports on your VPS/router) to bind ICE sockets to that range instead of ephemeral ports.

---

## Quick Install (~3–5 Minutes, Ubuntu 24.04 ARM64)

The fastest way to deploy on a fresh Ubuntu 24.04 `aarch64` machine is [install.sh](install.sh). It downloads the prebuilt **open-source** ARM64 binaries (`steamcmd`, `ua_host`, `libsteam_api.so`, `libil2cpp.so`, Mono `.so`s, and `battleye-bridge`) from [GitHub Releases](https://github.com/4yellowflash/unturned-arm64-native/releases), verifies SHA256 checksums, pulls Unity's official `2022.3.62f3` AndroidPlayer files directly from Unity's CDN, downloads Unturned Dedicated Server (`AppID 1110390`), and wires up `~/unturned/start.sh` and `~/unturned/update.sh`:

```bash
curl -fsSL https://raw.githubusercontent.com/4yellowflash/unturned-arm64-native/main/install.sh | bash
```

Optional flags:
```bash
# Custom install directory or enable optional BattlEye sidecar by default (requires box64 installed):
bash install.sh --dir ~/unturned --with-battleye
```

After installation:
```bash
~/unturned/start.sh +InternetServer/MyServer   # Start server (Ctrl+C or 'shutdown' to stop)
~/unturned/update.sh                           # Update Unturned when a new game patch drops
```

---

## Manual Build From Source (Ubuntu 24.04 ARM64)

### 1. Install Dependencies

```bash
sudo apt-get update
sudo apt-get install -y \
  git g++ cmake ninja-build pkg-config python3 \
  libssl-dev libcurl4-openssl-dev zlib1g-dev \
  liblzma-dev libzstd-dev libprotobuf-dev protobuf-compiler \
  p7zip-full cpio autoconf automake libtool gettext \
  libegl1 libgles2 libgl1-mesa-dri libgbm1
```

### 2. Download Unturned Dedicated Server (`AppID 1110390`)

The recommended native ARM64 way (no `box86`/`box64` needed) is **[steamcmd-arm64](https://github.com/4yellowflash/steamcmd-arm64)**:

```bash
git clone https://github.com/4yellowflash/steamcmd-arm64.git ~/steamcmdarm
cmake -S ~/steamcmdarm -B ~/steamcmdarm/build -DCMAKE_BUILD_TYPE=Release
cmake --build ~/steamcmdarm/build -j$(nproc)

~/steamcmdarm/build/steamcmd \
  +force_install_dir ~/unturned_ds \
  +login anonymous \
  +app_update 1110390 validate \
  +quit
```

*(Alternatively, you can download `AppID 1110390` on another machine or with standard SteamCMD and copy it to `~/unturned_ds`.)*

### 3. Build Native ARM64 `libsteam_api.so`

```bash
git clone https://github.com/4yellowflash/unturned-arm64-native.git ~/unturned-arm64-native
cd ~/unturned-arm64-native

mkdir -p third_party
git clone https://github.com/ValveSoftware/GameNetworkingSockets.git third_party/GameNetworkingSockets
cd third_party/GameNetworkingSockets
git apply ../../patches/gamenetworkingsockets-arm64-server.patch
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_SHARED_LIB=OFF \
  -DBUILD_STATIC_LIB=ON \
  -DBUILD_EXAMPLES=OFF \
  -DBUILD_TESTS=OFF \
  -DENABLE_ICE=ON \
  -DUSE_STEAMWEBRTC=OFF \
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON
cmake --build build --target GameNetworkingSockets_s -j$(nproc)
cd ../..

# Builds libsteam_api.so (automatically fetches libsteamcore from steamcmd-arm64,
# or pass -DSTEAMCORE_DIR=$HOME/steamcmdarm to reuse your local checkout)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
```

This produces `build/libsteam_api.so`.

### 4. Build `portmaster-unity` (`ua_host` + `libil2cpp_mono.so`)

```bash
mkdir -p ~/unity_arm_research && cd ~/unity_arm_research
git clone https://github.com/wild1walker/portmaster-unity.git
cd portmaster-unity
git apply ~/unturned-arm64-native/patches/portmaster-unity-headless-server.patch
# Build arm64 ua_host and runtime/mono64/out/arm64/libil2cpp_mono.so per portmaster-unity instructions
```

### 5. Build Native ARM64 Unity Mono (`unity-2022.3-mbe`)

Build [`Unity-Technologies/mono`](https://github.com/Unity-Technologies/mono) (branch `unity-2022.3-mbe`, with `portmaster-unity`'s `thread-exit-2022.3.patch` applied) for glibc `aarch64`, placing `libmonobdwgc-2.0.so`, `libmono-native.so`, and `libMonoPosixHelper.so` in `~/unity_arm_research/mono64/out/unity-2022.3-mbe/`.

### 6. Obtain Official Unity `2022.3.62f3` Android Player Files

Download the official Unity `2022.3.62f3` Android Build Support package from Unity (not redistributed here) and extract its `PlaybackEngines/AndroidPlayer/` directory to `~/unity_arm_research/unity_2022_3_62f3/player/`. Required files:
- `Variations/il2cpp/Release/Libs/arm64-v8a/libunity.so`
- `Variations/il2cpp/Release/Libs/arm64-v8a/libmain.so`
- `Variations/il2cpp/Managed/UnityEngine*.dll`
- `Data/unity default resources`

### 7. (Optional) Build the BattlEye `box64` Sidecar Bridge

Skip this step if you want 100% pure ARM64 with zero `box64` (`BattlEye_Secure False`). To enable optional BattlEye (`BattlEye_Secure True`), see [battleye-bridge/README.md](battleye-bridge/README.md):

```bash
sudo apt-get install -y gcc-x86-64-linux-gnu
cd ~/unturned-arm64-native/battleye-bridge
make all
make install PREFIX="$HOME/unturned_native"
```

### 8. Prepare & Launch

```bash
STEAM_API_SO="$HOME/unturned-arm64-native/build/libsteam_api.so" \
  python3 ~/unturned-arm64-native/scripts/prepare_unturned_native.py

cp ~/unturned-arm64-native/scripts/ServerHelper_NativeARM64.sh \
   ~/unturned-arm64-native/scripts/update_unturned_arm64.sh \
   ~/unturned_ds/
chmod +x ~/unturned_ds/ServerHelper_NativeARM64.sh ~/unturned_ds/update_unturned_arm64.sh
```

In `~/unturned_ds/Servers/<ServerName>/Config.txt`:
- Set **`Login_Token <your_304930_GSLT>`** from `steamcommunity.com/dev/managegameservers` for public internet play.
- **`VAC_Secure True`** is supported natively on ARM64!
- Set **`BattlEye_Secure False`** for 100% zero-`box64` mode, or **`BattlEye_Secure True`** together with `UA_BATTLEYE_BRIDGE=1` if you installed the optional BattlEye sidecar bridge.

Start the server:
```bash
cd ~/unturned_ds

# Pure 100% native ARM64 (zero box64, BattlEye_Secure False):
./ServerHelper_NativeARM64.sh +InternetServer/MyServer

# Native ARM64 + optional BattlEye via lightweight box64 sidecar (BattlEye_Secure True):
UA_BATTLEYE_BRIDGE=1 ./ServerHelper_NativeARM64.sh +InternetServer/MyServer

# With verbose Steamworks / P2P / BattlEye debug output:
STEAM_API_DEBUG=1 ./ServerHelper_NativeARM64.sh +InternetServer/MyServer
```

---

## Updating, Workshop & RocketMod

- **Game updates (same Unity `2022.3.62f3` version):** Run `~/unturned_ds/update_unturned_arm64.sh` (uses [`steamcmd-arm64`](https://github.com/4yellowflash/steamcmd-arm64) + re-runs `prepare_unturned_native.py`). All paths can be customized via environment variables (`UNTURNED_DS_DIR`, `UNTURNED_NATIVE_DIR`, `STEAMCMD_ARM64`, `STEAM_API_SO`, `PORTMASTER_UNITY_DIR`, `UNITY_ANDROID_PLAYER_DIR`, `MONO64_OUT_DIR`, `UA_HOST_BIN`, `UA_TICK_HZ`).
- **Workshop maps & dependencies:** Add Workshop IDs to `Servers/<Name>/WorkshopDownloadConfig.json` under `"File_IDs"`. Child dependencies (e.g., map asset packs) are fetched automatically.
- **RocketMod (LDM):** Copy `~/unturned_ds/Extras/Rocket.Unturned` to `~/unturned_ds/Modules/Rocket.Unturned` and restart — pure C# plugins run natively on ARM64.

## Known Limitations

- **BattlEye requires `box64` sidecar:** Because `BEServer_x64.so` is closed-source x86_64-only, enabling `BattlEye_Secure True` requires `UA_BATTLEYE_BRIDGE=1` + `box64` for that tiny sidecar process (~0.1% CPU, ~26–29 MB RAM). Leaving `UA_BATTLEYE_BRIDGE=0` keeps the server 100% emulation-free.
- **No Valve SDR Relays for Server Codes:** Open-source `GameNetworkingSockets` does not include Valve's proprietary Steam Datagram Relay network. Server Codes require configuring your own TURN relay (`STEAM_TURN_SERVER` / `STEAM_TURN_USER` / `STEAM_TURN_PASS`) for zero-port-forwarding connections, or optionally `STEAM_ICE_PORT_RANGE` if using open UDP ports. Without either configured, the server prints a yellow warning next to the Server Code banner.
- **Unity version upgrades:** If Unturned upgrades past Unity `2022.3.62f3`, `libunity.so` / `UnityEngine*.dll` and the two 4-byte offsets in `scripts/prepare_unturned_native.py` must be refreshed for the new Unity build.

## Credits & License

- Built on **[steamcmd-arm64](https://github.com/4yellowflash/steamcmd-arm64)** (`libsteamcore`), [ValveSoftware/GameNetworkingSockets](https://github.com/ValveSoftware/GameNetworkingSockets), [wild1walker/portmaster-unity](https://github.com/wild1walker/portmaster-unity), and [Unity-Technologies/mono](https://github.com/Unity-Technologies/mono).
- MIT License — see [LICENSE](LICENSE). Contains no proprietary Valve, Unity, BattlEye, or Unturned binaries or assets.
