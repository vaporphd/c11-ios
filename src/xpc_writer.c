/*
 * c11-ios — src/xpc_writer.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include "xpc_writer.h"

#include <string.h>

#define XPC_TYPE_BOOL 0x00002000u
#define XPC_TYPE_INT64 0x00003000u
#define XPC_TYPE_UINT64 0x00004000u
#define XPC_TYPE_DOUBLE 0x00005000u
#define XPC_TYPE_STRING 0x00009000u
#define XPC_TYPE_UUID 0x0000a000u
#define XPC_TYPE_ARRAY 0x0000e000u
#define XPC_TYPE_DICT 0x0000f000u
#define XPC_TYPE_NULL 0x00001000u
#define XPC_TYPE_DATA 0x00008000u

void xpcw_init(xpc_writer *w, uint8_t *buf, size_t cap) {
    w->p = buf;
    w->len = 0;
    w->cap = cap;
    w->ok = 1;
}

static void w_bytes(xpc_writer *w, const void *data, size_t n) {
    if (!w->ok || w->len + n > w->cap) {
        w->ok = 0;
        return;
    }
    memcpy(w->p + w->len, data, n);
    w->len += n;
}

void xpcw_u32(xpc_writer *w, uint32_t v) {
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    w_bytes(w, b, sizeof(b));
}

void xpcw_u64(xpc_writer *w, uint64_t v) {
    uint8_t b[8];
    for (int i = 0; i < 8; i++) {
        b[i] = (uint8_t)(v >> (8 * i));
    }
    w_bytes(w, b, sizeof(b));
}

static void w_pad4(xpc_writer *w) {
    static const uint8_t zero[4] = {0};
    w_bytes(w, zero, (4 - (w->len % 4)) % 4);
}

static void w_patch_u32(xpc_writer *w, size_t off, uint32_t value) {
    if (!w->ok) {
        return;
    }
    for (int i = 0; i < 4; i++) {
        w->p[off + (size_t)i] = (uint8_t)(value >> (8 * i));
    }
}

void xpcw_dict_open(xpc_writer *w, uint32_t count, xpc_dict_token *token) {
    xpcw_u32(w, XPC_TYPE_DICT);
    *token = w->len;
    xpcw_u32(w, 0);
    xpcw_u32(w, count);
}

void xpcw_dict_close(xpc_writer *w, xpc_dict_token token) {
    /* The length covers the count field and every entry after it. */
    w_patch_u32(w, token, (uint32_t)(w->len - token - 4));
}

void xpcw_key(xpc_writer *w, const char *key) {
    size_t n = strlen(key) + 1;
    w_bytes(w, key, n);
    w_pad4(w);
}

void xpcw_string(xpc_writer *w, const char *s) {
    size_t n = strlen(s) + 1;
    xpcw_u32(w, XPC_TYPE_STRING);
    xpcw_u32(w, (uint32_t)n);
    w_bytes(w, s, n);
    w_pad4(w);
}

void xpcw_uint64(xpc_writer *w, uint64_t value) {
    xpcw_u32(w, XPC_TYPE_UINT64);
    xpcw_u64(w, value);
}

void xpcw_double(xpc_writer *w, double value) {
    uint64_t bits;
    memcpy(&bits, &value, sizeof(bits));
    xpcw_u32(w, XPC_TYPE_DOUBLE);
    xpcw_u64(w, bits);
}

void xpcw_int64(xpc_writer *w, int64_t value) {
    xpcw_u32(w, XPC_TYPE_INT64);
    xpcw_u64(w, (uint64_t)value);
}

void xpcw_bool(xpc_writer *w, int value) {
    xpcw_u32(w, XPC_TYPE_BOOL);
    xpcw_u32(w, value ? 1u : 0u);
}

void xpcw_empty_dict(xpc_writer *w) {
    xpcw_u32(w, XPC_TYPE_DICT);
    xpcw_u32(w, 4);
    xpcw_u32(w, 0);
}

void xpcw_data(xpc_writer *w, const void *data, size_t len) {
    xpcw_u32(w, XPC_TYPE_DATA);
    xpcw_u32(w, (uint32_t)len);
    w_bytes(w, data, len);
    w_pad4(w);
}

void xpcw_null(xpc_writer *w) {
    xpcw_u32(w, XPC_TYPE_NULL);
}

void xpcw_array_open(xpc_writer *w, uint32_t count, xpc_dict_token *token) {
    xpcw_u32(w, XPC_TYPE_ARRAY);
    *token = w->len;
    xpcw_u32(w, 0);
    xpcw_u32(w, count);
}

void xpcw_array_close(xpc_writer *w, xpc_dict_token token) {
    w_patch_u32(w, token, (uint32_t)(w->len - token - 4));
}

void xpcw_payload_header(xpc_writer *w) {
    xpcw_u32(w, XPC_WRITER_BODY_MAGIC);
    xpcw_u32(w, XPC_WRITER_BODY_VERSION);
}

static void w_uuid(xpc_writer *w, const uint8_t uuid[16]) {
    xpcw_u32(w, XPC_TYPE_UUID);
    w_bytes(w, uuid, 16);
}

size_t xpcw_wrap(uint8_t *out, size_t cap, uint32_t flags, uint64_t msg_id, const uint8_t *body,
                 size_t body_len) {
    xpc_writer w;
    xpcw_init(&w, out, cap);
    xpcw_u32(&w, XPC_WRITER_WRAPPER_MAGIC);
    xpcw_u32(&w, flags);
    xpcw_u64(&w, body ? (uint64_t)body_len : 0);
    xpcw_u64(&w, msg_id);
    if (body != NULL && body_len > 0) {
        w_bytes(&w, body, body_len);
    }
    return w.ok ? w.len : 0;
}

size_t xpc_encode_empty_request(uint8_t *out, size_t cap) {
    uint8_t body[32];
    xpc_writer w;
    xpcw_init(&w, body, sizeof(body));
    xpcw_payload_header(&w);
    xpcw_empty_dict(&w);
    return xpcw_wrap(out, cap, XPC_FLAG_ALWAYS_SET, 0, body, w.len);
}

size_t xpc_encode_empty_wrapper(uint8_t *out, size_t cap, uint32_t flags, uint64_t msg_id) {
    return xpcw_wrap(out, cap, flags, msg_id, NULL, 0);
}

size_t xpc_encode_handshake(uint8_t *out, size_t cap, const uint8_t uuid[16],
                            uint64_t version_flags) {
    uint8_t body[512];
    xpc_writer w;
    xpcw_init(&w, body, sizeof(body));
    xpcw_payload_header(&w);

    xpc_dict_token root;
    xpcw_dict_open(&w, 5, &root);
    xpcw_key(&w, "MessageType");
    xpcw_string(&w, "Handshake");
    xpcw_key(&w, "MessagingProtocolVersion");
    xpcw_uint64(&w, 7);
    xpcw_key(&w, "UUID");
    w_uuid(&w, uuid);
    xpcw_key(&w, "Properties");
    {
        xpc_dict_token props;
        xpcw_dict_open(&w, 2, &props);
        xpcw_key(&w, "RemoteXPCVersionFlags");
        xpcw_uint64(&w, version_flags);
        xpcw_key(&w, "SensitivePropertiesVisible");
        xpcw_bool(&w, 1);
        xpcw_dict_close(&w, props);
    }
    xpcw_key(&w, "Services");
    xpcw_empty_dict(&w);
    xpcw_dict_close(&w, root);

    return xpcw_wrap(out, cap, XPC_FLAG_ALWAYS_SET | XPC_FLAG_DATA_PRESENT, 1, body, w.len);
}
