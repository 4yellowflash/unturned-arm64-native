// SPDX-License-Identifier: MIT
// Native ARM64 libdl.so.2 shim + optional BattlEye Box64 sidecar bridge for Unturned Dedicated Server.
//
// Installed as <unturned_native>/lib/libdl.so.2.so (and symlinked as liblibdl.so.2.so).
// Controlled by environment variables:
//   UA_BATTLEYE_BRIDGE=1   Enable the sidecar bridge when Unturned dlopen()s BEServer_x64.so (default: 0)
//   UA_BOX64_BIN=...       Path to box64 binary (default: $HOME/box64/build/box64, fallback: box64 on PATH)
//   UA_BE_SIDECAR_BIN=...  Path to x86_64 beserver_sidecar_x64 binary
#define _GNU_SOURCE
#include "be_bridge_proto.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>

#define BE_EXPORT __attribute__((visibility("default")))

typedef struct {
    const char* pstrGameVersion;
    void (*pfnPrintMessage)(const char* pstrMessage);
    void (*pfnKickPlayer)(int iPlayerID, const char* pstrReason);
    void (*pfnSendPacket)(int iPlayerID, const void* pvPacket, int nLength);
} BESV_GAME_DATA;

typedef struct {
    bool (*pfnExit)(void);
    void (*pfnRun)(void);
    void (*pfnCommand)(const char* pstrCommand);
    void (*pfnAddPlayer)(int iPlayerID, uint32_t ulAddress, uint16_t usPort, const char* pstrName);
    void (*pfnChangePlayerStatus)(int iPlayerID, int iStatus);
    void (*pfnReceivedPlayerGUID)(int iPlayerID, const void* pvGUID, int nLength);
    void (*pfnPlayerGUIDIsValid)(int iPlayerID, const void* pvGUID, int nLength);
    void (*pfnReceivedPacket)(int iPlayerID, const void* pvPacket, int nLength);
} BESV_BE_DATA;

static int g_bridge_sentinel = 0xBE5E27;
static pthread_mutex_t g_rpc_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_sock = -1;
static pid_t g_child = -1;
static BESV_GAME_DATA g_gd = {0};
static uint8_t* g_rx_buf = NULL;
static char g_so_path[1024] = {0};

static bool be_debug(void) {
    const char* v = getenv("STEAM_API_DEBUG");
    if (!v) v = getenv("UA_BATTLEYE_DEBUG");
    return v && (strcmp(v, "1") == 0 || strcmp(v, "true") == 0 || strcmp(v, "TRUE") == 0);
}

static bool bridge_enabled(void) {
    const char* e = getenv("UA_BATTLEYE_BRIDGE");
    return e && (strcmp(e, "1") == 0 || strcmp(e, "true") == 0 || strcmp(e, "TRUE") == 0);
}

static bool ends_with(const char* s, const char* suffix) {
    if (!s || !suffix) return false;
    size_t sl = strlen(s), su = strlen(suffix);
    return sl >= su && strcmp(s + sl - su, suffix) == 0;
}

typedef struct {
    uint8_t op;
    uint32_t len;
    uint8_t* data;
} QueuedCallback;

typedef struct {
    QueuedCallback* items;
    size_t count;
    size_t cap;
} CallbackQueue;

static void cbq_push(CallbackQueue* q, uint8_t op, const uint8_t* data, uint32_t len) {
    if (q->count == q->cap) {
        size_t ncap = q->cap ? q->cap * 2 : 8;
        QueuedCallback* nitems = (QueuedCallback*)realloc(q->items, ncap * sizeof(QueuedCallback));
        if (!nitems) return;
        q->items = nitems;
        q->cap = ncap;
    }
    uint8_t* copy = (uint8_t*)malloc(len + 1u);
    if (!copy) return;
    if (len > 0 && data) memcpy(copy, data, len);
    copy[len] = '\0';
    q->items[q->count].op = op;
    q->items[q->count].len = len;
    q->items[q->count].data = copy;
    q->count++;
}

static void dispatch_callback(uint8_t op, const uint8_t* data, uint32_t len) {
    switch (op) {
        case BE_CB_PRINT_MESSAGE:
            if (g_gd.pfnPrintMessage && len >= 1) {
                g_gd.pfnPrintMessage((const char*)data);
            }
            break;
        case BE_CB_KICK_PLAYER:
            if (g_gd.pfnKickPlayer && len >= 5) {
                int pid = (int)be_get_u32(data);
                g_gd.pfnKickPlayer(pid, (const char*)(data + 4));
            }
            break;
        case BE_CB_SEND_PACKET:
            if (g_gd.pfnSendPacket && len >= 4) {
                int pid = (int)be_get_u32(data);
                g_gd.pfnSendPacket(pid, data + 4, (int)(len - 4));
            }
            break;
        default:
            break;
    }
}

static void cbq_flush_and_free(CallbackQueue* q) {
    for (size_t i = 0; i < q->count; ++i) {
        dispatch_callback(q->items[i].op, q->items[i].data, q->items[i].len);
        free(q->items[i].data);
    }
    free(q->items);
    q->items = NULL;
    q->count = 0;
    q->cap = 0;
}

static bool wait_for_reply_locked(uint8_t expected_reply, uint8_t* out_payload, uint32_t expected_len, CallbackQueue* cbq) {
    if (g_sock < 0) return false;
    if (!g_rx_buf) {
        g_rx_buf = (uint8_t*)malloc(BE_MAX_FRAME_SIZE);
        if (!g_rx_buf) return false;
    }
    while (true) {
        uint8_t op = 0;
        uint32_t plen = 0;
        if (!be_recv_frame_hdr(g_sock, &op, &plen)) {
            fprintf(stderr, "[be-bridge-arm64] Sidecar socket closed unexpectedly\n");
            close(g_sock);
            g_sock = -1;
            return false;
        }
        if (plen > 0 && !be_read_all(g_sock, g_rx_buf, plen)) {
            close(g_sock);
            g_sock = -1;
            return false;
        }
        if (op == BE_CB_PRINT_MESSAGE || op == BE_CB_KICK_PLAYER || op == BE_CB_SEND_PACKET) {
            cbq_push(cbq, op, g_rx_buf, plen);
            continue;
        }
        if (op != expected_reply || plen < expected_len) {
            fprintf(stderr, "[be-bridge-arm64] Protocol mismatch: got op=0x%02x len=%u (expected 0x%02x len=%u)\n",
                    op, plen, expected_reply, expected_len);
            return false;
        }
        if (expected_len > 0 && out_payload) {
            memcpy(out_payload, g_rx_buf, expected_len);
        }
        return true;
    }
}

static void stop_sidecar_locked(void) {
    if (g_sock >= 0) {
        close(g_sock);
        g_sock = -1;
    }
    if (g_child > 0) {
        int status = 0;
        for (int i = 0; i < 20; ++i) {
            if (waitpid(g_child, &status, WNOHANG) == g_child) {
                g_child = -1;
                break;
            }
            usleep(50000);
        }
        if (g_child > 0) {
            kill(g_child, SIGTERM);
            waitpid(g_child, &status, 0);
            g_child = -1;
        }
    }
}

static bool start_sidecar_locked(const char* so_path) {
    if (g_sock >= 0) return true;

    const char* sidecar = getenv("UA_BE_SIDECAR_BIN");
    char sidecar_default[1024] = {0};
    if (!sidecar || !*sidecar) {
        // 1) Look next to this library: <prefix>/lib/libdl.so.2.so -> <prefix>/bin/beserver_sidecar_x64
        Dl_info dli;
        if (dladdr((void*)&start_sidecar_locked, &dli) && dli.dli_fname) {
            char lib_dir[1024];
            snprintf(lib_dir, sizeof(lib_dir), "%s", dli.dli_fname);
            char* slash = strrchr(lib_dir, '/');
            if (slash) {
                *slash = '\0';
                char* parent = strrchr(lib_dir, '/');
                if (parent) {
                    *parent = '\0';
                    snprintf(sidecar_default, sizeof(sidecar_default), "%s/bin/beserver_sidecar_x64", lib_dir);
                    if (access(sidecar_default, X_OK) == 0) sidecar = sidecar_default;
                }
            }
        }
        // 2) Fallback to $HOME/unturned_native/bin/beserver_sidecar_x64, then $HOME/be_bridge_exp/beserver_sidecar_x64
        const char* home = getenv("HOME");
        if (!sidecar || !*sidecar) {
            snprintf(sidecar_default, sizeof(sidecar_default), "%s/unturned_native/bin/beserver_sidecar_x64",
                     home ? home : ".");
            if (access(sidecar_default, X_OK) == 0) sidecar = sidecar_default;
        }
        if (!sidecar || !*sidecar) {
            snprintf(sidecar_default, sizeof(sidecar_default), "%s/be_bridge_exp/beserver_sidecar_x64",
                     home ? home : ".");
            sidecar = sidecar_default;
        }
    }
    if (access(sidecar, X_OK) != 0) {
        fprintf(stderr, "[be-bridge-arm64] Sidecar binary not found/executable: %s\n", sidecar);
        return false;
    }

    const char* box64 = getenv("UA_BOX64_BIN");
    char box64_default[1024];
    if (!box64 || !*box64) {
        const char* home = getenv("HOME");
        snprintf(box64_default, sizeof(box64_default), "%s/box64/build/box64", home ? home : "");
        if (access(box64_default, X_OK) == 0) {
            box64 = box64_default;
        } else {
            box64 = "box64";
        }
    }

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        perror("[be-bridge-arm64] socketpair");
        return false;
    }
    fcntl(sv[0], F_SETFD, FD_CLOEXEC);

    pid_t pid = fork();
    if (pid < 0) {
        perror("[be-bridge-arm64] fork");
        close(sv[0]);
        close(sv[1]);
        return false;
    }
    if (pid == 0) {
        close(sv[0]);
        char fd_str[32];
        snprintf(fd_str, sizeof(fd_str), "%d", sv[1]);
        // Keep box64 quiet and lean for the tiny BEServer_x64.so sidecar
        setenv("BOX64_NOBANNER", "1", 0);
        char* const args[] = {
            (char*)box64,
            (char*)sidecar,
            fd_str,
            (char*)so_path,
            NULL
        };
        execvp(box64, args);
        fprintf(stderr, "[be-bridge-arm64] execvp(%s) failed: %s\n", box64, strerror(errno));
        _exit(127);
    }

    close(sv[1]);
    g_sock = sv[0];
    g_child = pid;
    if (be_debug()) {
        fprintf(stderr, "[be-bridge-arm64] Spawned BattlEye box64 sidecar (pid=%d, so=%s)\n", (int)pid, so_path);
    }
    return true;
}

// ==================== Bridged BEServer_x64.so C API ====================

static int be_bridge_GetVer(void) {
    CallbackQueue cbq = {0};
    pthread_mutex_lock(&g_rpc_mu);
    int ver = 0;
    if (g_sock >= 0 && be_send_frame(g_sock, BE_OP_GET_VER, NULL, 0)) {
        uint8_t out[4] = {0};
        if (wait_for_reply_locked(BE_REPLY_INT, out, 4, &cbq)) {
            ver = (int)be_get_u32(out);
        }
    }
    pthread_mutex_unlock(&g_rpc_mu);
    cbq_flush_and_free(&cbq);
    return ver;
}

static bool be_bridge_Exit(void) {
    CallbackQueue cbq = {0};
    pthread_mutex_lock(&g_rpc_mu);
    bool ok = false;
    if (g_sock >= 0 && be_send_frame(g_sock, BE_OP_EXIT, NULL, 0)) {
        uint8_t b = 0;
        if (wait_for_reply_locked(BE_REPLY_BOOL, &b, 1, &cbq)) ok = (b != 0);
    }
    stop_sidecar_locked();
    pthread_mutex_unlock(&g_rpc_mu);
    cbq_flush_and_free(&cbq);
    return ok;
}

static void be_bridge_Run(void) {
    CallbackQueue cbq = {0};
    pthread_mutex_lock(&g_rpc_mu);
    if (g_sock >= 0 && be_send_frame(g_sock, BE_OP_RUN, NULL, 0)) {
        wait_for_reply_locked(BE_REPLY_VOID, NULL, 0, &cbq);
    }
    pthread_mutex_unlock(&g_rpc_mu);
    cbq_flush_and_free(&cbq);
}

static void be_bridge_Command(const char* cmd) {
    if (!cmd) cmd = "";
    CallbackQueue cbq = {0};
    pthread_mutex_lock(&g_rpc_mu);
    if (g_sock >= 0 && be_send_frame(g_sock, BE_OP_COMMAND, cmd, (uint32_t)strlen(cmd) + 1u)) {
        wait_for_reply_locked(BE_REPLY_VOID, NULL, 0, &cbq);
    }
    pthread_mutex_unlock(&g_rpc_mu);
    cbq_flush_and_free(&cbq);
}

static void be_bridge_AddPlayer(int pid, uint32_t addr, uint16_t port, const char* name) {
    if (!name) name = "";
    uint32_t nlen = (uint32_t)strlen(name) + 1u;
    uint8_t* buf = (uint8_t*)malloc(10u + nlen);
    if (!buf) return;
    be_put_u32(buf, (uint32_t)pid);
    be_put_u32(buf + 4, addr);
    be_put_u16(buf + 8, port);
    memcpy(buf + 10, name, nlen);
    CallbackQueue cbq = {0};
    pthread_mutex_lock(&g_rpc_mu);
    if (g_sock >= 0 && be_send_frame(g_sock, BE_OP_ADD_PLAYER, buf, 10u + nlen)) {
        wait_for_reply_locked(BE_REPLY_VOID, NULL, 0, &cbq);
    }
    pthread_mutex_unlock(&g_rpc_mu);
    free(buf);
    cbq_flush_and_free(&cbq);
}

static void be_bridge_ChangePlayerStatus(int pid, int status) {
    uint8_t buf[8];
    be_put_u32(buf, (uint32_t)pid);
    be_put_u32(buf + 4, (uint32_t)status);
    CallbackQueue cbq = {0};
    pthread_mutex_lock(&g_rpc_mu);
    if (g_sock >= 0 && be_send_frame(g_sock, BE_OP_CHANGE_PLAYER_STATUS, buf, 8)) {
        wait_for_reply_locked(BE_REPLY_VOID, NULL, 0, &cbq);
    }
    pthread_mutex_unlock(&g_rpc_mu);
    cbq_flush_and_free(&cbq);
}

static void be_bridge_send_id_blob(uint8_t op, int pid, const void* data, int len) {
    if (len < 0) len = 0;
    uint32_t ulen = (uint32_t)len;
    uint8_t* buf = (uint8_t*)malloc(4u + ulen);
    if (!buf) return;
    be_put_u32(buf, (uint32_t)pid);
    if (ulen > 0 && data) memcpy(buf + 4, data, ulen);
    CallbackQueue cbq = {0};
    pthread_mutex_lock(&g_rpc_mu);
    if (g_sock >= 0 && be_send_frame(g_sock, op, buf, 4u + ulen)) {
        wait_for_reply_locked(BE_REPLY_VOID, NULL, 0, &cbq);
    }
    pthread_mutex_unlock(&g_rpc_mu);
    free(buf);
    cbq_flush_and_free(&cbq);
}

static void be_bridge_ReceivedPlayerGUID(int pid, const void* guid, int len) {
    be_bridge_send_id_blob(BE_OP_RECEIVED_PLAYER_GUID, pid, guid, len);
}

static void be_bridge_PlayerGUIDIsValid(int pid, const void* guid, int len) {
    be_bridge_send_id_blob(BE_OP_PLAYER_GUID_IS_VALID, pid, guid, len);
}

static void be_bridge_ReceivedPacket(int pid, const void* pkt, int len) {
    be_bridge_send_id_blob(BE_OP_RECEIVED_PACKET, pid, pkt, len);
}

static bool be_bridge_Init(int integration_ver, BESV_GAME_DATA* pGameData, BESV_BE_DATA* pBEData) {
    if (!pGameData || !pBEData) return false;
    CallbackQueue cbq = {0};
    pthread_mutex_lock(&g_rpc_mu);
    g_gd = *pGameData;
    const char* gv = pGameData->pstrGameVersion ? pGameData->pstrGameVersion : "";
    uint32_t gvlen = (uint32_t)strlen(gv) + 1u;
    uint8_t* buf = (uint8_t*)malloc(4u + gvlen);
    if (!buf) {
        pthread_mutex_unlock(&g_rpc_mu);
        return false;
    }
    be_put_u32(buf, (uint32_t)integration_ver);
    memcpy(buf + 4, gv, gvlen);

    bool ok = false;
    if (g_sock >= 0 && be_send_frame(g_sock, BE_OP_INIT, buf, 4u + gvlen)) {
        uint8_t b = 0;
        if (wait_for_reply_locked(BE_REPLY_BOOL, &b, 1, &cbq)) ok = (b != 0);
    }
    free(buf);

    if (ok) {
        pBEData->pfnExit = be_bridge_Exit;
        pBEData->pfnRun = be_bridge_Run;
        pBEData->pfnCommand = be_bridge_Command;
        pBEData->pfnAddPlayer = be_bridge_AddPlayer;
        pBEData->pfnChangePlayerStatus = be_bridge_ChangePlayerStatus;
        pBEData->pfnReceivedPlayerGUID = be_bridge_ReceivedPlayerGUID;
        pBEData->pfnPlayerGUIDIsValid = be_bridge_PlayerGUIDIsValid;
        pBEData->pfnReceivedPacket = be_bridge_ReceivedPacket;
    }
    pthread_mutex_unlock(&g_rpc_mu);
    cbq_flush_and_free(&cbq);
    return ok;
}

// ==================== Exported dlopen / dlsym / dlclose shim for Mono DllImport("libdl.so.2") ====================

typedef void* (*real_dlopen_fn)(const char*, int);
typedef void* (*real_dlsym_fn)(void*, const char*);
typedef int (*real_dlclose_fn)(void*);

static void* resolve_libc_dl(const char* name) {
    void* fn = dlvsym(RTLD_NEXT, name, "GLIBC_2.34");
    if (!fn) fn = dlvsym(RTLD_NEXT, name, "GLIBC_2.17");
    return fn;
}

BE_EXPORT void* dlopen(const char* filename, int flags) {
    if (filename && ends_with(filename, "BEServer_x64.so")) {
        if (!bridge_enabled()) {
            if (be_debug()) {
                fprintf(stderr, "[be-bridge-arm64] BattlEye bridge disabled (set UA_BATTLEYE_BRIDGE=1 to enable)\n");
            }
            return NULL;
        }
        pthread_mutex_lock(&g_rpc_mu);
        snprintf(g_so_path, sizeof(g_so_path), "%s", filename);
        bool ok = start_sidecar_locked(g_so_path);
        pthread_mutex_unlock(&g_rpc_mu);
        return ok ? (void*)&g_bridge_sentinel : NULL;
    }
    real_dlopen_fn real_fn = (real_dlopen_fn)resolve_libc_dl("dlopen");
    return real_fn ? real_fn(filename, flags) : NULL;
}

BE_EXPORT void* dlsym(void* handle, const char* symbol) {
    if (handle == (void*)&g_bridge_sentinel) {
        if (!symbol) return NULL;
        if (strcmp(symbol, "GetVer") == 0) return (void*)be_bridge_GetVer;
        if (strcmp(symbol, "Init") == 0) return (void*)be_bridge_Init;
        return NULL;
    }
    real_dlsym_fn real_fn = (real_dlsym_fn)resolve_libc_dl("dlsym");
    return real_fn ? real_fn(handle, symbol) : NULL;
}

BE_EXPORT int dlclose(void* handle) {
    if (handle == (void*)&g_bridge_sentinel) {
        pthread_mutex_lock(&g_rpc_mu);
        stop_sidecar_locked();
        pthread_mutex_unlock(&g_rpc_mu);
        return 0;
    }
    real_dlclose_fn real_fn = (real_dlclose_fn)resolve_libc_dl("dlclose");
    return real_fn ? real_fn(handle) : 0;
}
