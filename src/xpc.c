/*
 * c11-ios — src/xpc.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xpc.h"

typedef struct {
    const uint8_t *p;
    size_t len;
    size_t off;
} reader;

static bool need(reader *r, size_t n) { return r->off + n <= r->len; }

static bool read_u32(reader *r, uint32_t *v) {
    if (!need(r, 4)) {
        return false;
    }
    const uint8_t *p = r->p + r->off;
    *v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    r->off += 4;
    return true;
}

static bool read_u64(reader *r, uint64_t *v) {
    uint32_t lo, hi;
    if (!read_u32(r, &lo) || !read_u32(r, &hi)) {
        return false;
    }
    *v = ((uint64_t)hi << 32) | lo;
    return true;
}

static bool skip(reader *r, size_t n) {
    if (!need(r, n)) {
        return false;
    }
    r->off += n;
    return true;
}

static size_t padding(size_t n) { return (4 - (n % 4)) % 4; }

static void free_value(xpc_value *v);

static xpc_value *new_value(xpc_kind kind) {
    xpc_value *v = calloc(1, sizeof(*v));
    if (v != NULL) {
        v->kind = kind;
    }
    return v;
}

static xpc_value *decode_value(reader *r, char *err, size_t errlen);

static char *decode_key(reader *r) {
    size_t start = r->off;
    while (r->off < r->len && r->p[r->off] != 0) {
        r->off++;
    }
    if (r->off >= r->len) {
        return NULL;
    }
    size_t n = r->off - start;
    char *s = malloc(n + 1);
    if (s == NULL) {
        return NULL;
    }
    memcpy(s, r->p + start, n);
    s[n] = 0;
    r->off++; /* NUL */
    if (!skip(r, padding(n + 1))) {
        free(s);
        return NULL;
    }
    return s;
}

static xpc_value *decode_dict(reader *r, char *err, size_t errlen) {
    uint32_t payload_len = 0, count = 0;
    if (!read_u32(r, &payload_len) || !read_u32(r, &count)) {
        snprintf(err, errlen, "xpc: truncated dictionary header");
        return NULL;
    }
    (void)payload_len;
    if (count > (r->len - r->off)) {
        snprintf(err, errlen, "xpc: dictionary count %u exceeds payload", count);
        return NULL;
    }
    xpc_value *v = new_value(XPC_DICT);
    if (v == NULL) {
        return NULL;
    }
    v->keys = calloc(count ? count : 1, sizeof(char *));
    v->values = calloc(count ? count : 1, sizeof(xpc_value *));
    if (v->keys == NULL || v->values == NULL) {
        free_value(v);
        return NULL;
    }
    for (uint32_t i = 0; i < count; i++) {
        char *key = decode_key(r);
        if (key == NULL) {
            snprintf(err, errlen, "xpc: truncated dictionary key");
            free_value(v);
            return NULL;
        }
        xpc_value *val = decode_value(r, err, errlen);
        if (val == NULL) {
            free(key);
            free_value(v);
            return NULL;
        }
        v->keys[i] = key;
        v->values[i] = val;
        v->pair_count = i + 1;
    }
    return v;
}

static xpc_value *decode_array(reader *r, char *err, size_t errlen) {
    uint32_t payload_len = 0, count = 0;
    if (!read_u32(r, &payload_len) || !read_u32(r, &count)) {
        snprintf(err, errlen, "xpc: truncated array header");
        return NULL;
    }
    (void)payload_len;
    if (count > (r->len - r->off)) {
        snprintf(err, errlen, "xpc: array count %u exceeds payload", count);
        return NULL;
    }
    xpc_value *v = new_value(XPC_ARRAY);
    if (v == NULL) {
        return NULL;
    }
    v->items = calloc(count ? count : 1, sizeof(xpc_value *));
    if (v->items == NULL) {
        free_value(v);
        return NULL;
    }
    for (uint32_t i = 0; i < count; i++) {
        v->items[i] = decode_value(r, err, errlen);
        if (v->items[i] == NULL) {
            free_value(v);
            return NULL;
        }
        v->item_count = i + 1;
    }
    return v;
}

static xpc_value *decode_value(reader *r, char *err, size_t errlen) {
    uint32_t type = 0;
    if (!read_u32(r, &type)) {
        snprintf(err, errlen, "xpc: truncated type tag");
        return NULL;
    }
    switch (type) {
    case 0x00001000: { /* null */
        return new_value(XPC_NULL);
    }
    case 0x00002000: { /* bool: 1 byte + 3 padding */
        if (!need(r, 1)) {
            break;
        }
        xpc_value *v = new_value(XPC_BOOL);
        if (v == NULL) {
            return NULL;
        }
        v->boolean = r->p[r->off] != 0;
        if (!skip(r, 4)) {
            free_value(v);
            break;
        }
        return v;
    }
    case 0x00003000: { /* int64 */
        uint64_t raw;
        if (!read_u64(r, &raw)) {
            break;
        }
        xpc_value *v = new_value(XPC_INT64);
        if (v == NULL) {
            return NULL;
        }
        v->integer = (int64_t)raw;
        return v;
    }
    case 0x00004000: { /* uint64 */
        uint64_t raw;
        if (!read_u64(r, &raw)) {
            break;
        }
        xpc_value *v = new_value(XPC_UINT64);
        if (v == NULL) {
            return NULL;
        }
        v->uinteger = raw;
        return v;
    }
    case 0x00005000: { /* double */
        uint64_t raw;
        if (!read_u64(r, &raw)) {
            break;
        }
        xpc_value *v = new_value(XPC_DOUBLE);
        if (v == NULL) {
            return NULL;
        }
        memcpy(&v->real, &raw, sizeof(raw));
        return v;
    }
    case 0x00007000: { /* date, nanoseconds */
        uint64_t raw;
        if (!read_u64(r, &raw)) {
            break;
        }
        xpc_value *v = new_value(XPC_DATE);
        if (v == NULL) {
            return NULL;
        }
        v->integer = (int64_t)raw;
        return v;
    }
    case 0x00008000: { /* data */
        uint32_t len = 0;
        if (!read_u32(r, &len) || !need(r, len)) {
            break;
        }
        xpc_value *v = new_value(XPC_DATA);
        if (v == NULL) {
            return NULL;
        }
        v->data = malloc(len ? len : 1);
        if (v->data == NULL) {
            free_value(v);
            return NULL;
        }
        memcpy(v->data, r->p + r->off, len);
        v->data_len = len;
        if (!skip(r, len) || !skip(r, padding(len))) {
            free_value(v);
            break;
        }
        return v;
    }
    case 0x00009000: { /* string */
        uint32_t len = 0;
        if (!read_u32(r, &len) || !need(r, len)) {
            break;
        }
        xpc_value *v = new_value(XPC_STRING);
        if (v == NULL) {
            return NULL;
        }
        v->string = malloc((size_t)len + 1);
        if (v->string == NULL) {
            free_value(v);
            return NULL;
        }
        memcpy(v->string, r->p + r->off, len);
        v->string[len] = 0;
        if (!skip(r, len) || !skip(r, padding(len))) {
            free_value(v);
            break;
        }
        return v;
    }
    case 0x0000a000: { /* uuid */
        if (!need(r, 16)) {
            break;
        }
        xpc_value *v = new_value(XPC_UUID);
        if (v == NULL) {
            return NULL;
        }
        memcpy(v->uuid, r->p + r->off, 16);
        if (!skip(r, 16)) {
            free_value(v);
            break;
        }
        return v;
    }
    case 0x0000e000:
        return decode_array(r, err, errlen);
    case 0x0000f000:
        return decode_dict(r, err, errlen);
    default:
        snprintf(err, errlen, "xpc: unknown type 0x%08x", type);
        return NULL;
    }
    snprintf(err, errlen, "xpc: truncated value (type 0x%08x)", type);
    return NULL;
}

void free_value(xpc_value *v) {
    if (v == NULL) {
        return;
    }
    free(v->string);
    free(v->data);
    for (size_t i = 0; i < v->item_count; i++) {
        free_value(v->items[i]);
    }
    free(v->items);
    for (size_t i = 0; i < v->pair_count; i++) {
        free(v->keys[i]);
        free_value(v->values[i]);
    }
    free(v->keys);
    free(v->values);
    free(v);
}

int xpc_decode_message(const uint8_t *buf, size_t len, xpc_message *out, char *err, size_t errlen) {
    memset(out, 0, sizeof(*out));
    reader r = {.p = buf, .len = len, .off = 0};
    uint32_t magic = 0;
    if (!read_u32(&r, &magic) || magic != XPC_WRAPPER_MAGIC) {
        snprintf(err, errlen, "xpc: bad wrapper magic");
        return -1;
    }
    if (!read_u32(&r, &out->flags) || !need(&r, 12)) {
        snprintf(err, errlen, "xpc: truncated wrapper header");
        return -1;
    }
    uint64_t body_len = 0;
    if (!read_u64(&r, &body_len) || !read_u64(&r, &out->msg_id)) {
        snprintf(err, errlen, "xpc: truncated wrapper header");
        return -1;
    }
    if (body_len == 0) {
        return 0;
    }
    if (body_len < 8 || body_len > (r.len - r.off)) {
        snprintf(err, errlen, "xpc: bad body length %llu", (unsigned long long)body_len);
        return -1;
    }
    uint32_t object_magic = 0, version = 0;
    if (!read_u32(&r, &object_magic) || !read_u32(&r, &version)) {
        snprintf(err, errlen, "xpc: truncated body header");
        return -1;
    }
    if (object_magic != XPC_OBJECT_MAGIC || version != XPC_BODY_VERSION) {
        snprintf(err, errlen, "xpc: bad body header");
        return -1;
    }
    out->body = decode_value(&r, err, errlen);
    if (out->body == NULL) {
        return -1;
    }
    if (out->body->kind != XPC_DICT) {
        snprintf(err, errlen, "xpc: top-level value is not a dictionary");
        xpc_free_message(out);
        return -1;
    }
    return 0;
}

void xpc_free_message(xpc_message *msg) {
    free_value(msg->body);
    msg->body = NULL;
}

const xpc_value *xpc_dict_get(const xpc_value *dict, const char *key) {
    if (dict == NULL || dict->kind != XPC_DICT) {
        return NULL;
    }
    for (size_t i = 0; i < dict->pair_count; i++) {
        if (strcmp(dict->keys[i], key) == 0) {
            return dict->values[i];
        }
    }
    return NULL;
}

const char *xpc_as_string(const xpc_value *v) {
    if (v != NULL && v->kind == XPC_STRING) {
        return v->string;
    }
    return NULL;
}

bool xpc_as_uint64(const xpc_value *v, uint64_t *out) {
    if (v == NULL) {
        return false;
    }
    if (v->kind == XPC_UINT64) {
        *out = v->uinteger;
        return true;
    }
    if (v->kind == XPC_INT64 && v->integer >= 0) {
        *out = (uint64_t)v->integer;
        return true;
    }
    return false;
}
