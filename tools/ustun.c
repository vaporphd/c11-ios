/*
 * c11-ios — tools/ustun.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * c11-ios-ustun <udid> [--hold seconds]
 *
 * Opens the CoreDeviceProxy packet tunnel, prints the addresses the device
 * assigned, and optionally keeps the tunnel open so the media stream can push
 * packets into it.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "c11_ios.h"

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: c11-ios-ustun <udid> [--hold seconds]\n");
        return 2;
    }
    const char *udid = argv[1];
    int hold = 0;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--hold") == 0 && i + 1 < argc) {
            hold = atoi(argv[++i]);
        }
    }

    c11_ios *ios = c11_ios_create();
    if (ios == NULL) {
        fprintf(stderr, "cannot create handle\n");
        return 1;
    }
    c11_ios_ustun *tun = NULL;
    if (c11_ios_ustun_open(ios, udid, &tun) != C11_IOS_OK) {
        fprintf(stderr, "tunnel: %s\n", c11_ios_last_error(ios));
        c11_ios_destroy(ios);
        return 1;
    }
    printf("tunnel client=%s server=%s\n", c11_ios_ustun_client_addr(tun),
           c11_ios_ustun_server_addr(tun));

    c11_ios_udp *sock = NULL;
    if (c11_ios_ustun_udp_open(tun, 0, &sock) == C11_IOS_OK) {
        printf("udp port=%u\n", (unsigned)c11_ios_ustun_udp_port(sock));
        if (hold > 0) {
            for (int i = 0; i < hold; i++) {
                unsigned char buf[2048];
                size_t got = 0;
                int rc = c11_ios_ustun_udp_recv(sock, buf, sizeof(buf), &got, 1000);
                if (rc == 0) {
                    printf("udp packet %zu bytes\n", got);
                    fflush(stdout);
                }
            }
            printf("udp drops=%llu\n", (unsigned long long)c11_ios_ustun_udp_drops(sock));
        }
        c11_ios_ustun_udp_close(sock);
    } else {
        fprintf(stderr, "udp: %s\n", c11_ios_last_error(ios));
    }

    c11_ios_ustun_close(tun);
    c11_ios_destroy(ios);
    return 0;
}
