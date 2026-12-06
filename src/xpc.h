/*
 * c11-ios — src/xpc.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * RemoteXPC value model and decoder. RSD pushes a Handshake message whose body
 * is a dictionary with Properties (UniqueDeviceID) and Services (name -> Port).
 */

#ifndef C11_IOS_XPC_H
#define C11_IOS_XPC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define XPC_WRAPPER_MAGIC 0x29b00b92u
#define XPC_OBJECT_MAGIC 0x42133742u
#define XPC_BODY_VERSION 5u

typedef enum {
    XPC_NULL = 0,
    XPC_BOOL,
    XPC_INT64,
    XPC_UINT64,
    XPC_DOUBLE,
    XPC_DATE,
    XPC_DATA,
    XPC_STRING,
    XPC_UUID,
    XPC_ARRAY,
    XPC_DICT,
} xpc_kind;

typedef struct xpc_value xpc_value;

struct xpc_value {
    xpc_kind kind;
    bool boolean;
    int64_t integer;
    uint64_t uinteger;
    double real;
    char *string;
    uint8_t *data;
    size_t data_len;
    uint8_t uuid[16];
    xpc_value **items; /* array */
    size_t item_count;
    char **keys; /* dictionary */
    xpc_value **values;
    size_t pair_count;
};

typedef struct {
    uint32_t flags;
    uint64_t msg_id;
    xpc_value *body; /* XPC_DICT */
} xpc_message;

/* Decode one complete RemoteXPC message. Returns 0 on success. */
int xpc_decode_message(const uint8_t *buf, size_t len, xpc_message *out, char *err, size_t errlen);

void xpc_free_message(xpc_message *msg);

/* Dictionary lookup; returns NULL when absent. */
const xpc_value *xpc_dict_get(const xpc_value *dict, const char *key);
const char *xpc_as_string(const xpc_value *v);
bool xpc_as_uint64(const xpc_value *v, uint64_t *out);

#endif /* C11_IOS_XPC_H */
