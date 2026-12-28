# Unturned Dedicated Server — 100% Native ARM64 (Zero `box64`)

Run a headless **Unturned Dedicated Server** (`AppID 1110390`, Unity `2022.3.62f3`) **100% natively on ARM64 (`aarch64`) Linux** with **zero x86_64 emulation**, full Steam GameServer GSLT authentication, Valve-signed Steam Datagram certificates, automatic Steam Workshop maps/mod dependencies, and native RocketMod support.

> **Downloading Unturned game files on ARM64 without `box64`:**
> Use our companion project **[steamcmd-arm64](https://github.com/4yellowflash/steamcmd-arm64)** to download and update Unturned Dedicated Server (`AppID 1110390`) natively on ARM64 instead of running x86 SteamCMD under `box86`/`box64` — or supply an existing `~/unturned_ds` directory downloaded however you prefer.

## Measured Performance (Oracle Cloud Ampere Neoverse-N1, 4 vCPU / 24 GB RAM)

| Metric | Tuned `Box64` (`STRONGMEM=1 BIGBLOCK=0`) | 100% Native ARM64 (`ua_host`) |
| --- | --- | --- |
| x86_64 code in `/proc/PID/maps` | Full (`UnityPlayer.so`, Mono, `steamclient.so`) | **0%** |
| Vanilla asset load (6,114 assets) | `23.2 – 23.8s` | **`11.8s` (~2× faster)** |
| Cold boot to `Loading level: 100%` (PEI) | `~31s` | **`19.1s`** |
| Idle / Peak RAM (RSS, PEI) | `~1,346 MiB` | **`1,015 MiB` idle / `1,061 MiB` peak** |
| Idle CPU (50 Hz tick) | Higher (double JIT + `STRONGMEM=1`) | **`9.2%` of 1 core** (`2.3%` of 4-core VM) |

## How It Works

Instead of running an x86_64 emulator (`box64`) or an Android container (`Waydroid`), this runs as a single ordinary glibc ARM64 Linux process:

1. **Unity Engine (`libunity.so`):** Uses Unity's own official `2022.3.62f3` `arm64-v8a` `libunity.so` hosted by a patched [`portmaster-unity`](https://github.com/wild1walker/portmaster-unity) (`ua_host`) shim with two 4-byte patches applied by [scripts/prepare_unturned_native.py](scripts/prepare_unturned_native.py) (headless `CustomRenderTextureManager::Update` guard + cross-platform `.masterbundle` loader) and Mesa `EGL_PLATFORM=surfaceless`.
2. **Game Logic & RocketMod (Mono):** Unmodified Unturned C# DLLs (`Assembly-CSharp.dll`, `SDG.*.dll`, and RocketMod plugins) are JIT-compiled straight to ARM64 machine code by native glibc ARM64 [`Unity-Technologies/mono`](https://github.com/Unity-Technologies/mono) (`unity-2022.3-mbe`).
3. **Steamworks (`libsteam_api.so`):** Clean-room native ARM64 `libsteam_api.so` ([src/steamapi/steam_api.cpp](src/steamapi/steam_api.cpp)) built on [`libsteamcore`](https://github.com/4yellowflash/steamcmd-arm64) + [`ValveSoftware/GameNetworkingSockets`](https://github.com/ValveSoftware/GameNetworkingSockets):
   - Persistent GSLT GameServer logon (`EMsg 5559`) + auto-reconnect on Steam CM drops
   - Real Valve-signed Ed25519 Steam Datagram Certificates (`EMsg 5621/5622`)
   - Real Steam client auth ticket validation (`ClientAuthList` / `ClientTicketAuthComplete`)
   - Full `ISteamInventory` deserialization (`DeserializeResult` / `CheckResultSteamID` / `GetResultItems` / `GetResultItemProperty` with HMAC-SHA1 verification & Valve Binary KeyValues parsing so Steam skins/cosmetics and dynamic properties work!)
   - A2S_INFO / A2S_PLAYER / A2S_RULES UDP query responder
   - Isolated anonymous-CM Steam Workshop downloader with child dependency resolution, atomic `.steam_ugc_meta` caching, accurate `time_updated` client/server timestamp matching, and update monitoring

---

## Setup Guide (Ubuntu 24.04 ARM64)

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
git apply ../../patches/gamenetworkingsockets-cert-no-ca.patch
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_SHARED_LIB=OFF \
  -DBUILD_STATIC_LIB=ON \
  -DBUILD_EXAMPLES=OFF \
  -DBUILD_TESTS=OFF \
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON
cmake --build build -j$(nproc)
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

### 7. Prepare & Launch

```bash
STEAM_API_SO="$HOME/unturned-arm64-native/build/libsteam_api.so" \
  python3 ~/unturned-arm64-native/scripts/prepare_unturned_native.py

cp ~/unturned-arm64-native/scripts/ServerHelper_NativeARM64.sh \
   ~/unturned-arm64-native/scripts/update_unturned_arm64.sh \
   ~/unturned_ds/
chmod +x ~/unturned_ds/ServerHelper_NativeARM64.sh ~/unturned_ds/update_unturned_arm64.sh
```

In `~/unturned_ds/Servers/<ServerName>/Config.txt`:
- Set **`BattlEye_Secure false`** (required because `BEServer_x64.so` is x86_64-only).
- Set **`Login_Token <your_304930_GSLT>`** from `steamcommunity.com/dev/managegameservers` for public internet play.

Start the server:
```bash
cd ~/unturned_ds
./ServerHelper_NativeARM64.sh +InternetServer/MyServer
```

---

## Updating, Workshop & RocketMod

- **Game updates (same Unity `2022.3.62f3` version):** Run `~/unturned_ds/update_unturned_arm64.sh` (uses [`steamcmd-arm64`](https://github.com/4yellowflash/steamcmd-arm64) + re-runs `prepare_unturned_native.py`). All paths can be customized via environment variables (`UNTURNED_DS_DIR`, `UNTURNED_NATIVE_DIR`, `STEAMCMD_ARM64`, `STEAM_API_SO`, `PORTMASTER_UNITY_DIR`, `UNITY_ANDROID_PLAYER_DIR`, `MONO64_OUT_DIR`, `UA_HOST_BIN`, `UA_TICK_HZ`).
- **Workshop maps & dependencies:** Add Workshop IDs to `Servers/<Name>/WorkshopDownloadConfig.json` under `"File_IDs"`. Child dependencies (e.g., map asset packs) are fetched automatically.
- **RocketMod (LDM):** Copy `~/unturned_ds/Extras/Rocket.Unturned` to `~/unturned_ds/Modules/Rocket.Unturned` and restart — pure C# plugins run natively on ARM64.

## Known Limitations

- **BattlEye:** `BEServer_x64.so` is x86_64-only, so native ARM64 runs with `BattlEye_Secure false`. (An optional hybrid `box64` fallback launcher `scripts/ServerHelper_ARM64.sh` + `box64-wrapper/` is included if you ever need x86_64 emulation with native `libsteam_api.so`.)
- **Direct UDP Networking:** Uses direct IP UDP via standalone `GameNetworkingSockets` (no Valve SDR relay), so UDP ports `Port` and `Port+1` (default `27015–27016`) must be open.
- **Unity version upgrades:** If Unturned upgrades past Unity `2022.3.62f3`, `libunity.so` / `UnityEngine*.dll` and the two 4-byte offsets in `scripts/prepare_unturned_native.py` must be refreshed for the new Unity build.

## Credits & License

- Built on **[steamcmd-arm64](https://github.com/4yellowflash/steamcmd-arm64)** (`libsteamcore`), [ValveSoftware/GameNetworkingSockets](https://github.com/ValveSoftware/GameNetworkingSockets), [wild1walker/portmaster-unity](https://github.com/wild1walker/portmaster-unity), and [Unity-Technologies/mono](https://github.com/Unity-Technologies/mono).
- MIT License — see [LICENSE](LICENSE). Contains no proprietary Valve, Unity, or Unturned binaries or assets.
