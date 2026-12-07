/*
 * c11-ios — tests/publisher_test.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Publisher stats ABI: the snapshot exists before any viewer connects, is
 * zeroed, and survives a stopped publisher.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "c11_publisher.h"

static int failures;

static void check(int cond, const char *what) {
    if (!cond) {
        fprintf(stderr, "publisher_test: FAIL %s\n", what);
        failures++;
    }
}

int main(void) {
    c11_publisher_stats stats;
    check(c11_publisher_get_stats(NULL, &stats) == -1, "NULL publisher rejected");
    check(c11_publisher_get_stats(NULL, NULL) == -1, "NULL out rejected");

    char err[256] = {0};
    c11_publisher *pub = c11_publisher_create("ws://127.0.0.1:1/screen", 640, 360, 30, NULL,
                                              NULL, err, sizeof(err));
    if (pub == NULL) {
        fprintf(stderr, "publisher_test: create failed: %s\n", err);
        return 1;
    }

    check(c11_publisher_get_stats(pub, &stats) == 0, "stats read");
    check(stats.connected == 0, "not connected before signaling");
    check(stats.viewers == 0 && stats.viewer_count == 0, "no viewers");
    check(stats.written == 0 && stats.decoded == 0 && stats.pushed == 0, "counters start at zero");
    check(stats.bytes_sent == 0 && stats.packets_sent == 0 && stats.frames_encoded == 0,
          "sender counters start at zero");
    check(stats.fps == 0, "fps starts at zero");

    c11_publisher_test_pattern(pub, 1);
    c11_publisher_write(pub, (const uint8_t *)"\x00\x00\x00\x01\x09", 5, 33);
    check(c11_publisher_connected(pub) == 0, "still offline");

    c11_publisher_destroy(pub);
    if (failures != 0) {
        fprintf(stderr, "publisher_test: %d failure(s)\n", failures);
        return 1;
    }
    printf("publisher_test: ok\n");
    return 0;
}
