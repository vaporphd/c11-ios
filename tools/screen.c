/*
 * c11-ios — tools/screen.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * c11-ios-screen <udid> [seconds]
 *
 * Opens the screen stream, prints the negotiated configuration and counts
 * access units for the given time. This is the live check for the C media
 * path before the device process uses it.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "c11_ios.h"

typedef struct {
    unsigned long long aus;
    unsigned long long keyframes;
    unsigned long long bytes;
    size_t first_len;
} counter;

static void on_au(void *ctx, const c11_ios_rtp_au *au) {
    counter *c = ctx;
    c->aus++;
    c->bytes += au->len;
    if (au->keyframe) {
        c->keyframes++;
    }
    if (c->first_len == 0) {
        c->first_len = au->len;
        printf("first AU: %zu bytes, keyframe=%d, ts=%u\n", au->len, au->keyframe,
               au->timestamp);
        fflush(stdout);
    }
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: c11-ios-screen <udid> [seconds]\n");
        return 2;
    }
    const char *udid = argv[1];
    int seconds = argc > 2 ? atoi(argv[2]) : 5;

    c11_ios *ios = c11_ios_create();
    if (ios == NULL) {
        fprintf(stderr, "cannot create handle\n");
        return 1;
    }
    counter counts = {0};
    c11_ios_screen *screen = c11_ios_screen_open(ios, udid, 0, 0, on_au, &counts);
    if (screen == NULL) {
        fprintf(stderr, "screen: %s\n", c11_ios_last_error(ios));
        c11_ios_destroy(ios);
        return 1;
    }
    char source_ip[46] = {0};
    uint16_t source_port = 0;
    c11_ios_screen_config(screen, source_ip, sizeof(source_ip), &source_port);
    c11_ios_screen_stats_t stats;
    c11_ios_screen_stats(screen, &stats);
    printf("stream source=%s:%u payload=%d fps=%d\n", source_ip, source_port, stats.payload_type,
           stats.framerate);

    for (int i = 0; i < seconds; i++) {
        sleep(1);
        c11_ios_screen_stats(screen, &stats);
        printf("t=%ds packets=%llu aus=%llu keys=%llu rtcp=%llu pli=%llu drops=%llu\n", i + 1,
               (unsigned long long)stats.packets, (unsigned long long)stats.aus,
               (unsigned long long)stats.keyframes, (unsigned long long)stats.rtcp_sent,
               (unsigned long long)stats.pli_sent, (unsigned long long)stats.drops);
        fflush(stdout);
    }
    printf("callback: aus=%llu keys=%llu bytes=%llu\n", counts.aus, counts.keyframes, counts.bytes);

    c11_ios_screen_close(screen);
    c11_ios_destroy(ios);
    return 0;
}
