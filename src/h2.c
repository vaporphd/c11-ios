/*
 * c11-ios — src/h2.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <string.h>
#include <unistd.h>

#include "h2.h"

static const char PREFACE[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";

static int write_all(int fd, const uint8_t *p, size_t len) {
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int read_all(int fd, uint8_t *p, size_t len) {
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

int h2_write_frame(int fd, uint8_t type, uint8_t flags, uint32_t stream_id,
                   const uint8_t *payload, uint32_t length) {
    uint8_t header[H2_FRAME_HEADER_LEN];
    header[0] = (uint8_t)(length >> 16);
    header[1] = (uint8_t)(length >> 8);
    header[2] = (uint8_t)length;
    header[3] = type;
    header[4] = flags;
    header[5] = (uint8_t)((stream_id >> 24) & 0x7f);
    header[6] = (uint8_t)(stream_id >> 16);
    header[7] = (uint8_t)(stream_id >> 8);
    header[8] = (uint8_t)stream_id;
    if (write_all(fd, header, sizeof(header)) != 0) {
        return -1;
    }
    if (length > 0 && write_all(fd, payload, length) != 0) {
        return -1;
    }
    return 0;
}

int h2_send_preface(int fd) {
    if (write_all(fd, (const uint8_t *)PREFACE, sizeof(PREFACE) - 1) != 0) {
        return -1;
    }
    return h2_write_frame(fd, H2_TYPE_SETTINGS, 0, 0, NULL, 0);
}

int h2_read_frame(int fd, uint8_t *buf, size_t cap, h2_frame *out) {
    if (cap < H2_FRAME_HEADER_LEN) {
        return -2;
    }
    if (read_all(fd, buf, H2_FRAME_HEADER_LEN) != 0) {
        return -1;
    }
    uint32_t length = ((uint32_t)buf[0] << 16) | ((uint32_t)buf[1] << 8) | buf[2];
    if (length > cap - H2_FRAME_HEADER_LEN) {
        return -2;
    }
    if (length > 0 && read_all(fd, buf + H2_FRAME_HEADER_LEN, length) != 0) {
        return -1;
    }
    out->length = length;
    out->type = buf[3];
    out->flags = buf[4];
    out->stream_id = ((uint32_t)buf[5] & 0x7f) << 24 | ((uint32_t)buf[6] << 16) |
                     ((uint32_t)buf[7] << 8) | buf[8];
    out->payload = buf + H2_FRAME_HEADER_LEN;
    return 0;
}
