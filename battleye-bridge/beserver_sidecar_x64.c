// SPDX-License-Identifier: MIT
// Lightweight x86_64 BattlEye sidecar process (runs unmodified BEServer_x64.so under box64).
// Invoked by libbeserver_bridge_arm64.so: beserver_sidecar_x64 <sock_fd> <path_to_BEServer_x64.so>
#define _GNU_SOURCE
#include "be_bridge_proto.h"

#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/prctl.h>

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

static int g_sock = -1;
static pthread_mutex_t g_tx_mu = PTHREAD_MUTEX_INITIALIZER;
static BESV_BE_DATA g_be = {0};
static char* g_game_ver = NULL;

static void send_locked(uint8_t op, const void* payload, uint32_t len) {
    pthread_mutex_lock(&g_tx_mu);
    be_send_frame(g_sock, op, payload, len);
    pthread_mutex_unlock(&g_tx_mu);
}

static void cb_print_message(const char* msg) {
    if (!msg) msg = "";
    uint32_t len = (uint32_t)strlen(msg) + 1u;
    send_locked(BE_CB_PRINT_MESSAGE, msg, len);
}

static void cb_kick_player(int player_id, const char* reason) {
    if (!reason) reason = "";
    uint32_t rlen = (uint32_t)strlen(reason) + 1u;
    uint8_t* buf = (uint8_t*)malloc(4u + rlen);
    if (!buf) return;
    be_put_u32(buf, (uint32_t)player_id);
    memcpy(buf + 4, reason, rlen);
    send_locked(BE_CB_KICK_PLAYER, buf, 4u + rlen);
    free(buf);
}

static void cb_send_packet(int player_id, const void* pkt, int len) {
    if (len < 0) len = 0;
    uint32_t ulen = (uint32_t)len;
    uint8_t* buf = (uint8_t*)malloc(4u + ulen);
    if (!buf) return;
    be_put_u32(buf, (uint32_t)player_id);
    if (ulen > 0 && pkt) memcpy(buf + 4, pkt, ulen);
    send_locked(BE_CB_SEND_PACKET, buf, 4u + ulen);
    free(buf);
}

static int parse_fd(const char* s) {
    int v = 0;
    if (!s || !*s) return -1;
    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (*s - '0');
        s++;
    }
    return v;
}

int main(int argc, char** argv) {
    signal(SIGPIPE, SIG_IGN);
    // Automatically terminate if the parent Unturned ARM64 process dies
    prctl(PR_SET_PDEATHSIG, SIGTERM);

    if (argc < 3) {
        fprintf(stderr, "[be-sidecar-x64] Usage: %s <sock_fd> <BEServer_x64.so>\n", argv[0]);
        return 1;
    }

    g_sock = parse_fd(argv[1]);
    const char* so_path = argv[2];

    void* lib = dlopen(so_path, RTLD_NOW);
    if (!lib) {
        fprintf(stderr, "[be-sidecar-x64] dlopen(%s) failed: %s\n", so_path, dlerror());
        return 2;
    }

    int (*fnGetVer)(void) = (int (*)(void))dlsym(lib, "GetVer");
    bool (*fnInit)(int, BESV_GAME_DATA*, BESV_BE_DATA*) =
        (bool (*)(int, BESV_GAME_DATA*, BESV_BE_DATA*))dlsym(lib, "Init");
    if (!fnInit) {
        fprintf(stderr, "[be-sidecar-x64] dlsym(Init) failed: %s\n", dlerror());
        dlclose(lib);
        return 3;
    }

    const char* dbg = getenv("STEAM_API_DEBUG");
    if (!dbg) dbg = getenv("UA_BATTLEYE_DEBUG");
    if (dbg && (strcmp(dbg, "1") == 0 || strcmp(dbg, "true") == 0 || strcmp(dbg, "TRUE") == 0)) {
        fprintf(stderr, "[be-sidecar-x64] Loaded %s cleanly (GetVer=%d)\n",
                so_path, fnGetVer ? fnGetVer() : -1);
    }

    uint8_t* rx = (uint8_t*)malloc(BE_MAX_FRAME_SIZE);
    if (!rx) return 4;

    bool running = true;
    while (running) {
        uint8_t op = 0;
        uint32_t plen = 0;
        if (!be_recv_frame_hdr(g_sock, &op, &plen)) break;
        if (plen > 0 && !be_read_all(g_sock, rx, plen)) break;

        switch (op) {
            case BE_OP_GET_VER: {
                int ver = fnGetVer ? fnGetVer() : 0;
                uint8_t out[4];
                be_put_u32(out, (uint32_t)ver);
                send_locked(BE_REPLY_INT, out, 4);
                break;
            }
            case BE_OP_INIT: {
                bool ok = false;
                if (plen >= 5) {
                    int integration_ver = (int)be_get_u32(rx);
                    rx[plen - 1] = '\0';
                    free(g_game_ver);
                    g_game_ver = strdup((const char*)(rx + 4));
                    BESV_GAME_DATA gd = {
                        g_game_ver ? g_game_ver : "",
                        cb_print_message,
                        cb_kick_player,
                        cb_send_packet,
                    };
                    memset(&g_be, 0, sizeof(g_be));
                    ok = fnInit(integration_ver, &gd, &g_be);
                }
                uint8_t b = ok ? 1 : 0;
                send_locked(BE_REPLY_BOOL, &b, 1);
                break;
            }
            case BE_OP_EXIT: {
                bool ok = g_be.pfnExit ? g_be.pfnExit() : true;
                uint8_t b = ok ? 1 : 0;
                send_locked(BE_REPLY_BOOL, &b, 1);
                running = false;
                break;
            }
            case BE_OP_RUN: {
                if (g_be.pfnRun) g_be.pfnRun();
                send_locked(BE_REPLY_VOID, NULL, 0);
                break;
            }
            case BE_OP_COMMAND: {
                if (g_be.pfnCommand && plen >= 1) {
                    rx[plen - 1] = '\0';
                    g_be.pfnCommand((const char*)rx);
                }
                send_locked(BE_REPLY_VOID, NULL, 0);
                break;
            }
            case BE_OP_ADD_PLAYER: {
                if (g_be.pfnAddPlayer && plen >= 11) {
                    int pid = (int)be_get_u32(rx);
                    uint32_t addr = be_get_u32(rx + 4);
                    uint16_t port = be_get_u16(rx + 8);
                    rx[plen - 1] = '\0';
                    g_be.pfnAddPlayer(pid, addr, port, (const char*)(rx + 10));
                }
                send_locked(BE_REPLY_VOID, NULL, 0);
                break;
            }
            case BE_OP_CHANGE_PLAYER_STATUS: {
                if (g_be.pfnChangePlayerStatus && plen >= 8) {
                    int pid = (int)be_get_u32(rx);
                    int status = (int)be_get_u32(rx + 4);
                    g_be.pfnChangePlayerStatus(pid, status);
                }
                send_locked(BE_REPLY_VOID, NULL, 0);
                break;
            }
            case BE_OP_RECEIVED_PLAYER_GUID: {
                if (g_be.pfnReceivedPlayerGUID && plen >= 4) {
                    int pid = (int)be_get_u32(rx);
                    g_be.pfnReceivedPlayerGUID(pid, rx + 4, (int)(plen - 4));
                }
                send_locked(BE_REPLY_VOID, NULL, 0);
                break;
            }
            case BE_OP_PLAYER_GUID_IS_VALID: {
                if (g_be.pfnPlayerGUIDIsValid && plen >= 4) {
                    int pid = (int)be_get_u32(rx);
                    g_be.pfnPlayerGUIDIsValid(pid, rx + 4, (int)(plen - 4));
                }
                send_locked(BE_REPLY_VOID, NULL, 0);
                break;
            }
            case BE_OP_RECEIVED_PACKET: {
                if (g_be.pfnReceivedPacket && plen >= 4) {
                    int pid = (int)be_get_u32(rx);
                    g_be.pfnReceivedPacket(pid, rx + 4, (int)(plen - 4));
                }
                send_locked(BE_REPLY_VOID, NULL, 0);
                break;
            }
            default:
                fprintf(stderr, "[be-sidecar-x64] Unknown op 0x%02x\n", op);
                running = false;
                break;
        }
    }

    free(rx);
    free(g_game_ver);
    dlclose(lib);
    close(g_sock);
    return 0;
}
