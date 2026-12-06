/*
 * c11-ios — tests/xpc_writer_test.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * The reference frames were captured from a working RemoteXPC client
 * connecting to the same device, so the encoder is byte-exact by test.
 */

#include <stdio.h>
#include <string.h>

#include "xpc_writer.h"

#define CHECK(x)                                                                     \
    do {                                                                             \
        if (!(x)) {                                                                  \
            fprintf(stderr, "fail line %d: %s\n", __LINE__, #x);                    \
            return 1;                                                                \
        }                                                                            \
    } while (0)

static void to_hex(const uint8_t *p, size_t n, char *out) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[i * 2] = digits[p[i] >> 4];
        out[i * 2 + 1] = digits[p[i] & 0xf];
    }
    out[n * 2] = 0;
}

static int matches(const uint8_t *buf, size_t len, const char *want) {
    char hex[4096];
    if (len * 2 + 1 > sizeof(hex)) {
        return 0;
    }
    to_hex(buf, len, hex);
    return strcmp(hex, want) == 0;
}

int main(void) {
    uint8_t buf[1024];
    size_t n;

    n = xpc_encode_empty_request(buf, sizeof(buf));
    CHECK(matches(buf, n,
                  "920bb0290100000014000000000000000000000000000000423713420500000000f00000"
                  "0400000000000000"));

    n = xpc_encode_empty_wrapper(buf, sizeof(buf), 0x201, 0);
    CHECK(matches(buf, n, "920bb0290102000000000000000000000000000000000000"));

    n = xpc_encode_empty_wrapper(buf, sizeof(buf),
                                 XPC_FLAG_ALWAYS_SET | XPC_FLAG_INIT_HANDSHAKE, 0);
    CHECK(matches(buf, n, "920bb0290100400000000000000000000000000000000000"));

    uint8_t uuid[16] = {0x11, 0x11, 0x11, 0x11, 0x22, 0x22, 0x33, 0x33,
                        0x44, 0x44, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55};
    n = xpc_encode_handshake(buf, sizeof(buf), uuid, 0x0100000000000006ULL);
    CHECK(matches(
        buf, n,
        "920bb02901010000f0000000000000000100000000000000423713420500000000f00000e000"
        "0000050000004d6573736167655479706500009000000a00000048616e647368616b65000000"
        "4d6573736167696e6750726f746f636f6c56657273696f6e00000000004000000700000000"
        "000000555549440000000000a000001111111122223333444455555555555550726f70657274"
        "696573000000f000004c0000000200000052656d6f746558504356657273696f6e466c616773"
        "00000000400000060000000000000153656e73697469766550726f7065727469657356697369"
        "626c650000002000000100000053657276696365730000000000f000000400000000000000"));

    /* Too small a buffer must fail rather than truncate. */
    CHECK(xpc_encode_handshake(buf, 8, uuid, 1) == 0);

    puts("xpc-writer ok");
    return 0;
}
