# Optional BattlEye Sidecar Bridge (`box64`)

Unturned's BattlEye server anti-cheat library (`BattlEye/BEServer_x64.so`, ~331 KB) is closed-source and shipped by BattlEye for x86_64 Linux only.

Rather than emulating the entire Unity engine, Mono JIT, PhysX, and Steamworks under `box64`, this optional bridge keeps the **entire Unturned server 100% native ARM64** and runs **only** the tiny unmodified `BEServer_x64.so` inside an isolated `box64` child process (`beserver_sidecar_x64`), bridged over a private `AF_UNIX` `socketpair`.

- **Disabled by default (`UA_BATTLEYE_BRIDGE=0`):** When disabled, zero `box64` processes are spawned and your server remains 100% native ARM64 (`BattlEye_Secure False`).
- **Opt-in (`UA_BATTLEYE_BRIDGE=1`):** Enables real BattlEye (`BattlEye_Secure True`) on `+InternetServer` so BattlEye-enabled clients can join your server and it appears as `BattlEye Required`.
- **Measured overhead (Oracle Ampere Neoverse-N1, 50 Hz PEI):**
  - `box64` sidecar CPU: **`~0.1%` of 1 core** (`1` thread)
  - `box64` sidecar RAM: **`~26 MB` idle / `~29 MB` with a live player**
  - Clean shutdown: sidecar sets `PR_SET_PDEATHSIG(SIGTERM)` and exits automatically when the server stops (0 orphan processes).

## Build & Install

You need `box64` installed on your ARM64 machine (either on `PATH` or at `$HOME/box64/build/box64`, or specified via `UA_BOX64_BIN`), and a C compiler for x86_64 (`gcc-x86-64-linux-gnu` on Ubuntu ARM64):

```bash
sudo apt-get install -y gcc-x86-64-linux-gnu
cd battleye-bridge
make all
make install PREFIX="$HOME/unturned_native"
```

*(If you don't want to install a cross-compiler on the ARM64 server, run `make arm64` on ARM64 and `make x64 CC_X64=gcc` on any x86_64 Linux machine, then copy `beserver_sidecar_x64` to `$HOME/unturned_native/bin/`.)*

## Usage

Set `BattlEye_Secure True` in `Servers/<Name>/Config.txt` and start the server with:

```bash
UA_BATTLEYE_BRIDGE=1 ./ServerHelper_NativeARM64.sh +InternetServer/MyServer
```

Optional environment variables:
- `UA_BATTLEYE_BRIDGE=0|1` — Toggle the sidecar bridge (default: `0`).
- `UA_BE_SIDECAR_BIN` — Path to `beserver_sidecar_x64` (auto-detected at `<prefix>/bin/beserver_sidecar_x64`).
- `UA_BOX64_BIN` — Path to `box64` (auto-detected at `$HOME/box64/build/box64`, falling back to `box64` on `PATH`).
- `STEAM_API_DEBUG=1` or `UA_BATTLEYE_DEBUG=1` — Enable verbose bridge diagnostics.

> **Note:** This repository contains only the clean-room C bridge code — no BattlEye binaries (`BEServer_x64.so`) are redistributed here. The sidecar loads your own `BEServer_x64.so` from your Unturned Dedicated Server installation.
