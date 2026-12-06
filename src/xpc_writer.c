/*
 * c11-ios — src/xpc_encode.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Minimal RemoteXPC encoder. Only the shapes the RSD client sends are
 * produced: the empty request, the init-handshake frames, and the device
 * Handshake dictionary. The wire layout follows the observed device format.
 */

#include "xpc_writer.h"

#include <string.h>

#define XPC_TYPE_NULL 0x00001000u
#define XPC_TYPE_BOOL 0x00002000u
#define XPC_TYPE_UINT64 0x00004000u
#define XPC_TYPE_STRING 0x00009000u
#define XPC_TYPE_UUID 0x0000a000u
#define XPC_TYPE_DICT 0x0000f000u

typedef struct {
    uint8_t *p;
    size_t len;
    size_t cap;
    int ok;
} wbuf;

static void w_bytes(wbuf *w, const void *data, size_t n) {
    if (!w->ok || w->len + n > w->cap) {
        w->ok = 0;
        return;
    }
    memcpy(w->p + w->len, data, n);
    w->len += n;
}

static void w_u32(wbuf *w, uint32_t v) {
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    w_bytes(w, b, sizeof(b));
}

static void w_u64(wbuf *w, uint64_t v) {
    uint8_t b[8];
    for (int i = 0; i < 8; i++) {
        b[i] = (uint8_t)(v >> (8 * i));
    }
    w_bytes(w, b, sizeof(b));
}

static void w_pad4(wbuf *w) {
    static const uint8_t zero[4] = {0};
    w_bytes(w, zero, (4 - (w->len % 4)) % 4);
}

/* dict_open writes type + length placeholder + count; returns the offset of
 * the length field so dict_close can patch it. */
static size_t dict_open(wbuf *w, uint32_t count) {
    w_u32(w, XPC_TYPE_DICT);
    size_t len_off = w->len;
    w_u32(w, 0);
    w_u32(w, count);
    return len_off;
}

static void dict_close(wbuf *w, size_t len_off, size_t body_start) {
    if (!w->ok) {
        return;
    }
    uint32_t body_len = (uint32_t)(w->len - body_start);
    for (int i = 0; i < 4; i++) {
        w->p[len_off + (size_t)i] = (uint8_t)(body_len >> (8 * i));
    }
}

static void w_key(wbuf *w, const char *key) {
    size_t n = strlen(key) + 1;
    w_bytes(w, key, n);
    w_pad4(w);
}

static void w_string(wbuf *w, const char *s) {
    size_t n = strlen(s) + 1;
    w_u32(w, XPC_TYPE_STRING);
    w_u32(w, (uint32_t)n);
    w_bytes(w, s, n);
    w_pad4(w);
}

static void w_bool(wbuf *w, int value) {
    w_u32(w, XPC_TYPE_BOOL);
    w_u32(w, value ? 1u : 0u);
}

static void w_uint64(wbuf *w, uint64_t value) {
    w_u32(w, XPC_TYPE_UINT64);
    w_u64(w, value);
}

static void w_uuid(wbuf *w, const uint8_t uuid[16]) {
    w_u32(w, XPC_TYPE_UUID);
    w_bytes(w, uuid, 16);
}

static void w_empty_dict(wbuf *w) {
    w_u32(w, XPC_TYPE_DICT);
    w_u32(w, 4);
    w_u32(w, 0);
}

/* wrap finishes a body into a RemoteXPC wrapper frame. */
static size_t wrap(uint8_t *out, size_t cap, uint32_t flags, uint64_t msg_id, const wbuf *body) {
    wbuf w = {.p = out, .len = 0, .cap = cap, .ok = 1};
    w_u32(&w, XPC_WRITER_WRAPPER_MAGIC);
    w_u32(&w, flags);
    w_u64(&w, body ? (uint64_t)body->len : 0);
    w_u64(&w, msg_id);
    if (body != NULL && body->len > 0) {
        w_bytes(&w, body->p, body->len);
    }
    return w.ok ? w.len : 0;
}

size_t xpc_encode_empty_request(uint8_t *out, size_t cap) {
    uint8_t bodybuf[32];
    wbuf body = {.p = bodybuf, .len = 0, .cap = sizeof(bodybuf), .ok = 1};
    w_u32(&body, XPC_WRITER_BODY_MAGIC);
    w_u32(&body, XPC_WRITER_BODY_VERSION);
    w_empty_dict(&body);
    return wrap(out, cap, XPC_FLAG_ALWAYS_SET, 0, &body);
}

size_t xpc_encode_empty_wrapper(uint8_t *out, size_t cap, uint32_t flags, uint64_t msg_id) {
    return wrap(out, cap, flags, msg_id, NULL);
}

size_t xpc_encode_handshake(uint8_t *out, size_t cap, const uint8_t uuid[16],
                            uint64_t version_flags) {
    uint8_t bodybuf[512];
    wbuf body = {.p = bodybuf, .len = 0, .cap = sizeof(bodybuf), .ok = 1};
    w_u32(&body, XPC_WRITER_BODY_MAGIC);
    w_u32(&body, XPC_WRITER_BODY_VERSION);

    size_t dict_len = dict_open(&body, 5);
    size_t dict_start = dict_len + 4;

    w_key(&body, "MessageType");
    w_string(&body, "Handshake");
    w_key(&body, "MessagingProtocolVersion");
    w_uint64(&body, 7);
    w_key(&body, "UUID");
    w_uuid(&body, uuid);
    w_key(&body, "Properties");
    {
        size_t props_len = dict_open(&body, 2);
        size_t props_start = props_len + 4;
        w_key(&body, "RemoteXPCVersionFlags");
        w_uint64(&body, version_flags);
        w_key(&body, "SensitivePropertiesVisible");
        w_bool(&body, 1);
        dict_close(&body, props_len, props_start);
    }
    w_key(&body, "Services");
    w_empty_dict(&body);
    dict_close(&body, dict_len, dict_start);

    return wrap(out, cap, XPC_FLAG_ALWAYS_SET | XPC_FLAG_DATA_PRESENT, 1, &body);
}
