// SPDX-License-Identifier: MIT
// Wire protocol between native ARM64 libbeserver_bridge_arm64.so and x86_64 beserver_sidecar_x64 (under box64).
#pragma once

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum {
    // ARM64 -> x64 RPC requests
    BE_OP_GET_VER              = 0x01,
    BE_OP_INIT                 = 0x02,
    BE_OP_EXIT                 = 0x03,
    BE_OP_RUN                  = 0x04,
    BE_OP_COMMAND              = 0x05,
    BE_OP_ADD_PLAYER           = 0x06,
    BE_OP_CHANGE_PLAYER_STATUS = 0x07,
    BE_OP_RECEIVED_PLAYER_GUID = 0x08,
    BE_OP_PLAYER_GUID_IS_VALID = 0x09,
    BE_OP_RECEIVED_PACKET      = 0x0A,

    // x64 -> ARM64 callbacks (may arrive synchronously during any RPC or asynchronously between RPCs)
    BE_CB_PRINT_MESSAGE        = 0x41,
    BE_CB_KICK_PLAYER          = 0x42,
    BE_CB_SEND_PACKET          = 0x43,

    // x64 -> ARM64 RPC replies
    BE_REPLY_VOID              = 0x80,
    BE_REPLY_INT               = 0x81,
    BE_REPLY_BOOL              = 0x82,
};

#define BE_MAX_FRAME_SIZE (1024u * 1024u)

static inline bool be_write_all(int fd, const void* buf, size_t len) {
    const uint8_t* p = (const uint8_t*)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += (size_t)n;
    }
    return true;
}

static inline bool be_read_all(int fd, void* buf, size_t len) {
    uint8_t* p = (uint8_t*)buf;
    size_t got = 0;
    while (got < len) {
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        got += (size_t)n;
    }
    return true;
}

static inline bool be_send_frame(int fd, uint8_t op, const void* payload, uint32_t payload_len) {
    uint8_t hdr[5];
    uint32_t total = payload_len + 1u;
    hdr[0] = (uint8_t)(total & 0xFFu);
    hdr[1] = (uint8_t)((total >> 8) & 0xFFu);
    hdr[2] = (uint8_t)((total >> 16) & 0xFFu);
    hdr[3] = (uint8_t)((total >> 24) & 0xFFu);
    hdr[4] = op;
    if (!be_write_all(fd, hdr, 5)) return false;
    if (payload_len > 0 && !be_write_all(fd, payload, payload_len)) return false;
    return true;
}

static inline bool be_recv_frame_hdr(int fd, uint8_t* out_op, uint32_t* out_payload_len) {
    uint8_t hdr[5];
    if (!be_read_all(fd, hdr, 5)) return false;
    uint32_t total = (uint32_t)hdr[0] |
                     ((uint32_t)hdr[1] << 8) |
                     ((uint32_t)hdr[2] << 16) |
                     ((uint32_t)hdr[3] << 24);
    if (total == 0 || total > BE_MAX_FRAME_SIZE) return false;
    *out_op = hdr[4];
    *out_payload_len = total - 1u;
    return true;
}

static inline void be_put_u16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}
static inline void be_put_u32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}
static inline uint16_t be_get_u16(const uint8_t* p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static inline uint32_t be_get_u32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
