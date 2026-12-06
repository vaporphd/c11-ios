/*
 * c11-ios — tests/xpc_encode.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Test-only RemoteXPC encoder. Kept in tests so the library stays decode-only.
 */

#ifndef C11_IOS_XPC_ENCODE_H
#define C11_IOS_XPC_ENCODE_H

#include <stdint.h>
#include <string.h>

#include "xpc.h"

typedef struct {
    uint8_t buf[4096];
    size_t len;
} writer;

static void w_u32(writer *w, uint32_t v) {
    uint8_t *p = w->buf + w->len;
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
    w->len += 4;
}

static void w_u64(writer *w, uint64_t v) {
    w_u32(w, (uint32_t)v);
    w_u32(w, (uint32_t)(v >> 32));
}

static void w_pad(writer *w, size_t n) {
    while (n-- > 0) {
        w->buf[w->len++] = 0;
    }
}

static void w_string(writer *w, const char *s) {
    size_t n = strlen(s);
    w_u32(w, 0x00009000);
    w_u32(w, (uint32_t)n);
    memcpy(w->buf + w->len, s, n);
    w->len += n;
    w_pad(w, (4 - (n % 4)) % 4);
}

static void w_key(writer *w, const char *s) {
    size_t n = strlen(s);
    memcpy(w->buf + w->len, s, n);
    w->len += n;
    w->buf[w->len++] = 0;
    w_pad(w, (4 - ((n + 1) % 4)) % 4);
}

/* Dictionary assembles entries into a scratch buffer first. */
typedef struct {
    uint8_t buf[4096];
    size_t len;
} entries;

static void e_string(entries *e, const char *s) {
    size_t n = strlen(s);
    *(uint32_t *)(e->buf + e->len) = 0x00009000;
    e->len += 4;
    *(uint32_t *)(e->buf + e->len) = (uint32_t)n;
    e->len += 4;
    memcpy(e->buf + e->len, s, n);
    e->len += n;
    while (e->len % 4) {
        e->buf[e->len++] = 0;
    }
}

static void e_dict(entries *e, const entries *inner, uint32_t count) {
    *(uint32_t *)(e->buf + e->len) = 0x0000f000;
    e->len += 4;
    *(uint32_t *)(e->buf + e->len) = (uint32_t)inner->len;
    e->len += 4;
    *(uint32_t *)(e->buf + e->len) = count;
    e->len += 4;
    memcpy(e->buf + e->len, inner->buf, inner->len);
    e->len += inner->len;
}

static void w_dict(writer *w, const entries *e, uint32_t count) {
    w_u32(w, 0x0000f000);
    w_u32(w, (uint32_t)e->len);
    w_u32(w, count);
    memcpy(w->buf + w->len, e->buf, e->len);
    w->len += e->len;
}


#endif /* C11_IOS_XPC_ENCODE_H */
