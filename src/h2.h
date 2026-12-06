/*
 * c11-ios — src/h2.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Minimal HTTP/2 frame layer for RSD: preface, SETTINGS, and reading DATA
 * frames. HPACK decoding is not needed for the RSD handshake, which the device
 * pushes as a DATA body.
 */

#ifndef C11_IOS_H2_H
#define C11_IOS_H2_H

#include <stddef.h>
#include <stdint.h>

#define H2_FRAME_HEADER_LEN 9
#define H2_TYPE_DATA 0
#define H2_TYPE_HEADERS 1
#define H2_TYPE_SETTINGS 4
#define H2_TYPE_PING 6
#define H2_TYPE_GOAWAY 7
#define H2_TYPE_WINDOW_UPDATE 8

typedef struct {
    uint32_t length;
    uint8_t type;
    uint8_t flags;
    uint32_t stream_id;
    const uint8_t *payload;
} h2_frame;

/* h2_send_preface writes the client preface and an empty SETTINGS frame. */
int h2_send_preface(int fd);

/* h2_read_frame reads one frame into buf (header + payload). Returns 0 on
 * success, -1 on I/O error and -2 on a malformed frame. */
int h2_read_frame(int fd, uint8_t *buf, size_t cap, h2_frame *out);

/* h2_write_frame writes one frame with the given payload. */
int h2_write_frame(int fd, uint8_t type, uint8_t flags, uint32_t stream_id,
                   const uint8_t *payload, uint32_t length);

#endif /* C11_IOS_H2_H */
