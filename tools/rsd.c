/*
 * c11-ios — tools/rsd.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Connect to an RSD endpoint over an existing tunnel and print the handshake:
 * the device UDID and the service-to-port table.
 *
 *   c11-ios-rsd <host> <port>
 *
 * The host is the tunnel address printed by `pymobiledevice3 remote
 * start-tunnel --native` (or any other tunnel). The handshake UUID defaults to
 * remoted's on such a link, falling back to the host id when unavailable.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "remotepairing.h"
#include "rsd.h"

static int connect_host(const char *host, int port) {
    struct sockaddr_in6 sa6;
    struct sockaddr_in sa4;
    memset(&sa6, 0, sizeof(sa6));
    memset(&sa4, 0, sizeof(sa4));
    if (strchr(host, ':') != NULL) {
        sa6.sin6_family = AF_INET6;
        sa6.sin6_port = htons((uint16_t)port);
        if (inet_pton(AF_INET6, host, &sa6.sin6_addr) != 1) {
            fprintf(stderr, "bad address: %s\n", host);
            return -1;
        }
        int fd = socket(AF_INET6, SOCK_STREAM, 0);
        if (fd >= 0 && connect(fd, (struct sockaddr *)&sa6, sizeof(sa6)) != 0) {
            fprintf(stderr, "connect %s:%d: %s\n", host, port, strerror(errno));
            close(fd);
            return -1;
        }
        return fd;
    }
    sa4.sin_family = AF_INET;
    sa4.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &sa4.sin_addr) != 1) {
        fprintf(stderr, "bad address: %s\n", host);
        return -1;
    }
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0 && connect(fd, (struct sockaddr *)&sa4, sizeof(sa4)) != 0) {
        fprintf(stderr, "connect %s:%d: %s\n", host, port, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static int try_handshake(const char *host, int port, const uint8_t uuid[16], rsd_handshake *out,
                         char *err, size_t errlen) {
    int fd = connect_host(host, port);
    if (fd < 0) {
        snprintf(err, errlen, "no connection");
        return -1;
    }
    int rc = rsd_handshake_from_fd_uuid(fd, uuid, out, err, errlen);
    close(fd);
    return rc;
}

static void print_handshake(const rsd_handshake *hs) {
    printf("udid=%s services=%zu\n", hs->udid, hs->service_count);
    for (size_t i = 0; i < hs->service_count; i++) {
        printf("%-58s %u\n", hs->services[i].name, hs->services[i].port);
    }
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);

    uint8_t uuid[16];
    if (rsd_remoted_uuid(uuid) != 0 && rsd_default_uuid(uuid) != 0) {
        fprintf(stderr, "cannot derive a handshake uuid\n");
        return 1;
    }

    char err[512] = {0};
    rsd_handshake hs;

    if (argc >= 2 && strcmp(argv[1], "--native") == 0) {
        const char *udid = argc > 2 ? argv[2] : getenv("C11_UDID");
        if (udid == NULL) {
            fprintf(stderr, "usage: %s --native <udid>\n", argv[0]);
            return 2;
        }
        remotepairing_tunnel *tunnel = remotepairing_open(udid, err, sizeof(err));
        if (tunnel == NULL) {
            fprintf(stderr, "%s\n", err);
            return 1;
        }
        const char *ip = remotepairing_tunnel_ip(tunnel);
        int ports[16];
        int count = remotepairing_find_ports(ip, ports, 16);
        if (count <= 0) {
            fprintf(stderr, "no RSD port on tunnel %s\n", ip);
            remotepairing_close(tunnel);
            return 1;
        }
        int ok = -1;
        for (int i = 0; i < count; i++) {
            if (try_handshake(ip, ports[i], uuid, &hs, err, sizeof(err)) == 0) {
                ok = 0;
                break;
            }
        }
        remotepairing_close(tunnel);
        if (ok != 0) {
            fprintf(stderr, "handshake: %s\n", err);
            return 1;
        }
        print_handshake(&hs);
        return 0;
    }

    if (argc < 3) {
        fprintf(stderr, "usage: %s <host> <port> | --native <udid>\n", argv[0]);
        return 2;
    }
    if (try_handshake(argv[1], atoi(argv[2]), uuid, &hs, err, sizeof(err)) != 0) {
        fprintf(stderr, "handshake: %s\n", err);
        return 1;
    }
    print_handshake(&hs);
    return 0;
}
