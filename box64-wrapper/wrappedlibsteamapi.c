// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define _GNU_SOURCE
#include <dlfcn.h>

#include "wrappedlibs.h"

#include "wrapper.h"
#include "bridge.h"
#include "librarian/library_private.h"
#include "x64emu.h"
#include "debug.h"
#include "callback.h"
#include "emu/x64emu_private.h"
#include "box64context.h"

const char* libsteamapiName = "libsteam_api.so";
#define ALTNAME "/usr/local/lib/libsteam_api_arm64.so"

#define LIBNAME libsteamapi

#include "generated/wrappedlibsteamapitypes.h"

#include "wrappercallback.h"

// x86_64 SysV ABI passes >16-byte struct return (SteamIPAddress_t, 20 bytes) via hidden sret pointer in %rdi.
// AArch64 AAPCS64 uses x8 instead, so bridge cleanly through SteamAPI_ISteamGameServer_GetPublicIP_Out.
typedef void (*get_public_ip_out_t)(void*, void*);

EXPORT void* my_SteamAPI_ISteamGameServer_GetPublicIP(x64emu_t* emu, void* out, void* self)
{
    (void)emu;
    if (out) {
        memset(out, 0, 20);
        if (my_lib && my_lib->w.lib) {
            get_public_ip_out_t fn = (get_public_ip_out_t)dlsym(my_lib->w.lib, "SteamAPI_ISteamGameServer_GetPublicIP_Out");
            if (fn) fn(self, out);
        }
    }
    return out;
}

// Ignore optional x86_64 debug/warning callback function pointers to avoid cross-arch native calls
EXPORT void my_SteamAPI_ISteamNetworkingUtils_SetDebugOutputFunction(x64emu_t* emu, void* self, int detail_level, void* fn)
{
    (void)emu; (void)self; (void)detail_level; (void)fn;
}

EXPORT void my_SteamAPI_ISteamUtils_SetWarningMessageHook(x64emu_t* emu, void* self, void* fn)
{
    (void)emu; (void)self; (void)fn;
}

#include "wrappedlib_init.h"
