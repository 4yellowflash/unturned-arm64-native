#!/usr/bin/env python3
"""
Prepares/updates ~/unturned_native/ from ~/unturned_ds/ to run Unturned Dedicated Server
(Unity 2022.3.62f3) 100% natively on ARM64 Linux (ZERO box64 / ZERO x86_64 emulation).
Safe to re-run after any `steamcmd +app_update 1110390`.
"""
import json, os, shutil, struct, zipfile

SRC = os.path.expanduser(os.environ.get("UNTURNED_DS_DIR", "~/unturned_ds"))
SRC_DATA = os.path.join(SRC, "Unturned_Headless_Data")
DST = os.path.expanduser(os.environ.get("UNTURNED_NATIVE_DIR", "~/unturned_native"))
PLAYER = os.path.expanduser(os.environ.get("UNITY_ANDROID_PLAYER_DIR", "~/unity_arm_research/unity_2022_3_62f3/player"))
PREBUILT = os.path.expanduser(os.environ.get("PREBUILT_DIR", ""))
PU = os.path.expanduser(os.environ.get("PORTMASTER_UNITY_DIR", "~/unity_arm_research/portmaster-unity"))
MONO_OUT = os.path.expanduser(os.environ.get("MONO64_OUT_DIR", "~/unity_arm_research/mono64/out/unity-2022.3-mbe"))
STEAM_SO = os.path.expanduser(os.environ.get("STEAM_API_SO", "~/unturned-arm64-native/build/libsteam_api.so"))

ANDROID_PLATFORM = 13

def vaddr_to_foff(elf: bytes, vaddr: int) -> int:
    e_phoff = struct.unpack("<Q", elf[32:40])[0]
    e_phentsize, e_phnum = struct.unpack("<HH", elf[54:58])
    for i in range(e_phnum):
        ph = e_phoff + i * e_phentsize
        p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align = struct.unpack("<IIQQQQQQ", elf[ph:ph+56])
        if p_type == 1 and p_vaddr <= vaddr < p_vaddr + p_filesz:
            return p_offset + (vaddr - p_vaddr)
    raise RuntimeError(f"vaddr {hex(vaddr)} not in PT_LOAD")

def patch_libunity(src_so: str, dst_so: str):
    """Apply two 4-byte patches to Unity 2022.3.62f3 arm64-v8a Release libunity.so:
      1. CustomRenderTextureManager::Update (0x7914d8) -> ret (headless server strips Hidden/BlitCopy)
      2. SerializedFile::ReadMetadata<false> target_platform check (0x9b4e00) -> nop
         (allows loading unmodified Linux64 .masterbundle & Workshop mods directly!)
    """
    b = bytearray(open(src_so, "rb").read())
    patches = [
        (0x7914d8, bytes.fromhex("e80f1dfc"), bytes.fromhex("c0035fd6"), "CustomRenderTextureManager::Update -> ret"),
        (0x9b4e00, bytes.fromhex("e1350054"), bytes.fromhex("1f2003d5"), "SerializedFile::ReadMetadata target_platform -> nop"),
    ]
    for vaddr, orig, repl, desc in patches:
        foff = vaddr_to_foff(b, vaddr)
        cur = bytes(b[foff:foff+4])
        assert cur in (orig, repl), f"Unexpected bytes at {hex(vaddr)}: {cur.hex()}"
        b[foff:foff+4] = repl
        print(f"  patched libunity.so {hex(vaddr)}: {desc}")
    open(dst_so, "wb").write(b)
    os.chmod(dst_so, 0o755)

def patch_globalgamemanagers(data: bytes) -> bytes:
    """Patch BuildSettings.m_GraphicsAPIs: [21 (Vulkan), 17 (OpenGLCore)] -> [11 (OpenGLES3), 11]."""
    needle = bytes.fromhex("020000001500000011000000")
    repl   = bytes.fromhex("020000000b0000000b000000")
    idx = data.rfind(needle)
    if idx != -1:
        b = bytearray(data)
        b[idx:idx+len(needle)] = repl
        print(f"  patched BuildSettings.m_GraphicsAPIs [21,17] -> [11,11] (GLES3) at {idx}")
        return bytes(b)
    return data

def patch_serialized_platform(data: bytes) -> bytes:
    if len(data) < 64:
        return data
    try:
        meta_sz, file_sz, ver, data_off, endian = struct.unpack(">IIIIB", data[:17])
        if ver < 17 or ver > 30 or endian not in (0, 1):
            return data
        pos = 48 if ver >= 22 else 20
        end = data.index(b"\x00", pos)
        uvers = data[pos:end].decode("ascii", errors="strict")
        if not uvers.startswith("2022.3"):
            return data
        plat_off = end + 1
        plat = struct.unpack("<i", data[plat_off:plat_off+4])[0]
        if plat == 24:
            b = bytearray(data)
            b[plat_off:plat_off+4] = struct.pack("<i", ANDROID_PLATFORM)
            return bytes(b)
    except Exception:
        pass
    return data

os.makedirs(DST, exist_ok=True)
lib_dir = os.path.join(DST, "lib")
os.makedirs(lib_dir, exist_ok=True)

# 1. Symlink Unturned runtime directories & root files into DST
for name in [
    "Bundles", "Maps", "Localization", "Extras", "Modules", "Servers", "Sandbox", "Logs",
    "Content", "LoadingScreens", "BattlEye", "CuratedMapIcons", "linux64", "steamapps",
    "EconInfo.bin", "Status.json", "StreamerNames.json", "steam_appid.txt",
]:
    src_p = os.path.join(SRC, name)
    dst_p = os.path.join(DST, name)
    if os.path.exists(src_p):
        if os.path.islink(dst_p):
            os.unlink(dst_p)
        if not os.path.exists(dst_p):
            os.symlink(src_p, dst_p)

# Symlink Mono etc config
etc_dst = os.path.join(DST, "assets/bin/Data/Managed/etc")
os.makedirs(os.path.dirname(etc_dst), exist_ok=True)
if os.path.islink(etc_dst):
    os.unlink(etc_dst)
if not os.path.exists(etc_dst):
    os.symlink(os.path.join(SRC_DATA, "MonoBleedingEdge/etc"), etc_dst)

# 2. Populate lib/ (100% ARM64)
patch_libunity(
    os.path.join(PLAYER, "Variations/il2cpp/Release/Libs/arm64-v8a/libunity.so"),
    os.path.join(lib_dir, "libunity.so"),
)
if PREBUILT:
    copies = [
        (os.path.join(PLAYER, "Variations/il2cpp/Release/Libs/arm64-v8a/libmain.so"), "libmain.so"),
        (os.path.join(PREBUILT, "lib/libil2cpp.so"), "libil2cpp.so"),
        (os.path.join(PREBUILT, "lib/libsteam_api.so"), "libsteam_api.so"),
        (os.path.join(PREBUILT, "lib/libmonobdwgc-2.0.so"), "libmonobdwgc-2.0.so"),
        (os.path.join(PREBUILT, "lib/libmono-native.so"), "libmono-native.so"),
        (os.path.join(PREBUILT, "lib/libMonoPosixHelper.so"), "libMonoPosixHelper.so"),
    ]
    if os.path.exists(os.path.join(PREBUILT, "lib/libdl.so.2.so")):
        copies.append((os.path.join(PREBUILT, "lib/libdl.so.2.so"), "libdl.so.2.so"))
else:
    copies = [
        (os.path.join(PLAYER, "Variations/il2cpp/Release/Libs/arm64-v8a/libmain.so"), "libmain.so"),
        (os.path.join(PU, "runtime/mono64/out/arm64/libil2cpp_mono.so"), "libil2cpp.so"),
        (STEAM_SO, "libsteam_api.so"),
        (os.path.join(MONO_OUT, "libmonobdwgc-2.0.so"), "libmonobdwgc-2.0.so"),
        (os.path.join(MONO_OUT, "libmono-native.so"), "libmono-native.so"),
        (os.path.join(MONO_OUT, "libMonoPosixHelper.so"), "libMonoPosixHelper.so"),
    ]
for src_f, dst_name in copies:
    shutil.copy2(src_f, os.path.join(lib_dir, dst_name))
    print(f"  lib/{dst_name} OK")
if os.path.exists(os.path.join(lib_dir, "libdl.so.2.so")):
    sym = os.path.join(lib_dir, "liblibdl.so.2.so")
    if os.path.islink(sym) or os.path.exists(sym):
        os.unlink(sym)
    os.symlink("libdl.so.2.so", sym)
if PREBUILT:
    bin_dir = os.path.join(DST, "bin")
    os.makedirs(bin_dir, exist_ok=True)
    for bname in ("ua_host", "beserver_sidecar_x64"):
        src_b = os.path.join(PREBUILT, "bin", bname)
        if os.path.exists(src_b):
            dst_b = os.path.join(bin_dir, bname)
            shutil.copy2(src_b, dst_b)
            os.chmod(dst_b, 0o755)
            print(f"  bin/{bname} OK")

# 3. Build Managed/ (Unturned game DLLs + Unity 2022.3.62f3 Android engine modules)
managed_dst = os.path.join(DST, "Managed")
os.makedirs(managed_dst, exist_ok=True)
for fn in os.listdir(managed_dst):
    p = os.path.join(managed_dst, fn)
    if os.path.islink(p):
        os.unlink(p)
src_managed = os.path.join(SRC_DATA, "Managed")
for fn in os.listdir(src_managed):
    if fn.endswith(".dll"):
        os.symlink(os.path.join(src_managed, fn), os.path.join(managed_dst, fn))
android_managed = os.path.join(PLAYER, "Variations/il2cpp/Managed")
for fn in os.listdir(android_managed):
    if fn.endswith(".dll"):
        dst_f = os.path.join(managed_dst, fn)
        if os.path.islink(dst_f):
            os.unlink(dst_f)
        os.symlink(os.path.join(android_managed, fn), dst_f)
print(f"  Managed/ synced ({len(os.listdir(managed_dst))} DLLs)")

# 4. Read game version & build-guid from Unturned files
app_guid = "b887bc76-fa1f-4ee1-8314-43da2ad896e3"
boot_cfg = os.path.join(SRC_DATA, "boot.config")
if os.path.exists(boot_cfg):
    for line in open(boot_cfg):
        if line.startswith("build-guid="):
            g = line.split("=", 1)[1].strip()
            if len(g) == 32:
                app_guid = f"{g[:8]}-{g[8:12]}-{g[12:16]}-{g[16:20]}-{g[20:32]}"

ver_name = "3.26.3.17"
status_p = os.path.join(SRC, "Status.json")
if os.path.exists(status_p):
    try:
        st = json.load(open(status_p))
        ver_name = st.get("Game", {}).get("Version", ver_name)
    except Exception:
        pass

# 5. Build Unturned.apk (STORE, uncompressed)
apk_path = os.path.join(DST, "Unturned.apk")
patched_count = 0
with zipfile.ZipFile(apk_path, "w", compression=zipfile.ZIP_STORED) as zf:
    zf.writestr("assets/bin/Data/unity_app_guid", app_guid)
    udr = os.path.join(PLAYER, "Data/unity default resources")
    if os.path.exists(udr):
        zf.write(udr, "assets/bin/Data/unity default resources")
    for root, dirs, files in os.walk(SRC_DATA):
        rel_root = os.path.relpath(root, SRC_DATA)
        if rel_root == ".":
            dirs[:] = [d for d in dirs if d not in ("Managed", "MonoBleedingEdge", "Plugins")]
        for fn in sorted(files):
            full = os.path.join(root, fn)
            rel = fn if rel_root == "." else os.path.join(rel_root, fn)
            arc = "assets/bin/Data/" + rel
            raw = open(full, "rb").read()
            new_raw = patch_serialized_platform(raw)
            if new_raw is not raw:
                patched_count += 1
            if rel == "globalgamemanagers":
                new_raw = patch_globalgamemanagers(new_raw)
            zf.writestr(arc, new_raw)
print(f"  Built {apk_path} ({os.path.getsize(apk_path)/1024/1024:.1f} MiB, patched {patched_count} files)")

# 6. Write unity.ver markers so libunity does not try to unpack IL2CPP resources
for sub in ("data/files/il2cpp", "data/external/il2cpp"):
    d = os.path.join(DST, sub)
    os.makedirs(d, exist_ok=True)
    open(os.path.join(d, "unity.ver"), "w").write(app_guid)

# 7. Write android_package.json
pkg_json = {
    "package": "com.smartlydressedgames.unturned",
    "apk": "Unturned.apk",
    "version_name": ver_name,
    "version_code": 1,
    "min_sdk": 22,
    "target_sdk": 33,
    "unity_version": "2022.3.62f3",
    "scripting": "mono",
    "gc_time_slice_ms": 3,
}
json.dump(pkg_json, open(os.path.join(DST, "android_package.json"), "w"), indent=2)
print(f"Ready: {DST} (Unturned {ver_name}, guid {app_guid})")
