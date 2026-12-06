/*
 * c11-ios — tests/xpc_test.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x)                                                                     \
    do {                                                                             \
        if (!(x)) {                                                                  \
            fprintf(stderr, "fail line %d: %s\n", __LINE__, #x);                    \
            return 1;                                                                \
        }                                                                            \
    } while (0)

#include "xpc.h"

#include "xpc_encode.h"

int main(void) {
    /* Build: {MessageType: "Handshake", Properties: {UniqueDeviceID: "udid-1"},
     *         Services: {"svc.one": {Port: "4242"}}} */
    entries props = {0}, services = {0}, nested = {0}, top = {0};
    w_key((writer *)&props, "UniqueDeviceID");
    e_string(&props, "udid-1");

    /* {"Port": "4242"} */
    w_key((writer *)&nested, "Port");
    e_string(&nested, "4242");

    /* {"svc.one": {"Port": "4242"}} */
    w_key((writer *)&services, "svc.one");
    e_dict(&services, &nested, 1);

    w_key((writer *)&top, "MessageType");
    e_string(&top, "Handshake");
    w_key((writer *)&top, "Properties");
    e_dict(&top, &props, 1);
    w_key((writer *)&top, "Services");
    e_dict(&top, &services, 1);

    writer dict = {0};
    w_dict(&dict, &top, 3);

    writer msg = {0};
    w_u32(&msg, XPC_WRAPPER_MAGIC);
    w_u32(&msg, 0);
    w_u64(&msg, 8 + dict.len);
    w_u64(&msg, 1);
    w_u32(&msg, XPC_OBJECT_MAGIC);
    w_u32(&msg, XPC_BODY_VERSION);
    memcpy(msg.buf + msg.len, dict.buf, dict.len);
    msg.len += dict.len;

    xpc_message decoded;
    char err[256] = {0};
    if (xpc_decode_message(msg.buf, msg.len, &decoded, err, sizeof(err)) != 0) {
        fprintf(stderr, "decode: %s\n", err);
        return 1;
    }
    const xpc_value *type = xpc_dict_get(decoded.body, "MessageType");
    CHECK(type != NULL && strcmp(xpc_as_string(type), "Handshake") == 0);
    const xpc_value *properties = xpc_dict_get(decoded.body, "Properties");
    CHECK(properties != NULL);
    const xpc_value *udid = xpc_dict_get(properties, "UniqueDeviceID");
    CHECK(udid != NULL && strcmp(xpc_as_string(udid), "udid-1") == 0);
    const xpc_value *services_v = xpc_dict_get(decoded.body, "Services");
    CHECK(services_v != NULL);
    const xpc_value *svc = xpc_dict_get(services_v, "svc.one");
    CHECK(svc != NULL);
    uint64_t port = 0;
    const xpc_value *port_v = xpc_dict_get(svc, "Port");
    CHECK(port_v != NULL);
    CHECK(xpc_as_uint64(port_v, &port) || xpc_as_string(port_v) != NULL);
    if (xpc_as_string(port_v) != NULL) {
        CHECK(strcmp(xpc_as_string(port_v), "4242") == 0);
    }
    xpc_free_message(&decoded);

    /* Truncated input must fail, not crash. */
    xpc_message broken;
    CHECK(xpc_decode_message(msg.buf, 2, &broken, err, sizeof(err)) != 0);
    CHECK(xpc_decode_message(msg.buf, msg.len - 8, &broken, err, sizeof(err)) != 0);

    puts("xpc ok");
    return 0;
}
