/*
 * c11-ios — tests/screen_test.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * RTCP byte layouts. Without a receiver report the device stops the stream, so
 * the exact bytes matter; the expectation matches what the Go path sent.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "screen.h"

static int failures;

static void check(int cond, const char *what) {
    if (!cond) {
        fprintf(stderr, "screen_test: FAIL %s\n", what);
        failures++;
    }
}

static void test_pli(void) {
    uint8_t pli[12] = {0};
    check(screen_build_pli(pli, 0x11223344, 0x55667788) == 0, "pli built");
    const uint8_t want[12] = {0x81, 0xce, 0x00, 0x02, 0x11, 0x22, 0x33,
                              0x44, 0x55, 0x66, 0x77, 0x88};
    check(memcmp(pli, want, sizeof(want)) == 0, "pli bytes");
}

static void test_rr(void) {
    uint8_t rr[128];
    size_t len = screen_build_rr(rr, sizeof(rr), 0xaabbccdd, 0x01020304, "iosdrv");
    check(len == 32, "rr compound length");
    /* RR: V=2 count=1, PT=201, length 7, sender ssrc, source ssrc. */
    check(rr[0] == 0x81 && rr[1] == 201 && rr[2] == 0 && rr[3] == 7, "rr header");
    check(rr[4] == 0xaa && rr[7] == 0xdd, "rr sender ssrc");
    check(rr[8] == 0x01 && rr[11] == 0x04, "rr source ssrc");
    /* SDES: header, length 3, ssrc, CNAME item, padding. */
    check(rr[12] == 0x81 && rr[13] == 202 && rr[14] == 0 && rr[15] == 3, "sdes header");
    check(rr[16] == 0xaa && rr[19] == 0xdd, "sdes ssrc");
    check(rr[20] == 1 && rr[21] == 6 && memcmp(rr + 22, "iosdrv", 6) == 0, "cname");
    check(rr[28] == 0 && rr[29] == 0 && rr[30] == 0 && rr[31] == 0, "sdes end");
}

static void test_overflow(void) {
    uint8_t small[16];
    check(screen_build_rr(small, sizeof(small), 1, 2, "iosdrv") == 0, "small buffer rejected");
    check(screen_build_pli(NULL, 1, 2) == -1, "null pli rejected");
}

int main(void) {
    test_pli();
    test_rr();
    test_overflow();
    if (failures != 0) {
        fprintf(stderr, "screen_test: %d failure(s)\n", failures);
        return 1;
    }
    printf("screen_test: ok\n");
    return 0;
}
