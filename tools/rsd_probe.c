/*
 * c11-ios — tools/rsd_probe.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Connect to an RSD endpoint, send the HTTP/2 client preface and dump the
 * frames the device sends back. Spike for the QUIC tunnel (M1c).
 */

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int connect_scoped(const char *addr_with_scope, int port) {
    char addr[128];
    snprintf(addr, sizeof(addr), "%s", addr_with_scope);
    unsigned scope = 0;
    char *pct = strchr(addr, '%');
    if (pct) {
        *pct = '\0';
        scope = (unsigned)strtoul(pct + 1, NULL, 10);
    }
    struct sockaddr_in6 sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin6_family = AF_INET6;
    sa.sin6_port = htons((uint16_t)port);
    sa.sin6_scope_id = scope;
    if (inet_pton(AF_INET6, addr, &sa.sin6_addr) != 1) {
        return -1;
    }
    int fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    int rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
    if (rc != 0) {
        int e = errno;
        fprintf(stderr, "connect rc=%d errno=%d (%s) scope=%u addr=%s port=%d\n", rc, e,
                strerror(e), scope, addr, port);
        close(fd);
        return -1;
    }
    return fd;
}

static void dump_frames(const unsigned char *buf, size_t len) {
    size_t off = 0;
    while (off + 9 <= len) {
        size_t flen = ((size_t)buf[off] << 16) | ((size_t)buf[off + 1] << 8) | buf[off + 2];
        unsigned type = buf[off + 3];
        unsigned flags = buf[off + 4];
        uint32_t sid = ((uint32_t)buf[off + 5] & 0x7f) << 24 | ((uint32_t)buf[off + 6] << 16) |
                       ((uint32_t)buf[off + 7] << 8) | buf[off + 8];
        printf("frame type=%u flags=0x%02x stream=%u len=%zu\n", type, flags, sid, flen);
        if (off + 9 + flen > len) {
            printf("  (truncated)\n");
            return;
        }
        const unsigned char *body = buf + off + 9;
        if (type == 0 && flen > 0) { /* DATA */
            printf("  data: ");
            size_t n = flen < 64 ? flen : 64;
            for (size_t i = 0; i < n; i++) {
                printf("%02x", body[i]);
            }
            printf("\n");
        }
        if (type == 4) { /* SETTINGS */
            for (size_t i = 0; i + 6 <= flen; i += 6) {
                unsigned id = ((unsigned)body[i] << 8) | body[i + 1];
                unsigned v = ((unsigned)body[i + 2] << 24) | ((unsigned)body[i + 3] << 16) |
                             ((unsigned)body[i + 4] << 8) | body[i + 5];
                printf("  setting %u=%u\n", id, v);
            }
        }
        off += 9 + flen;
    }
    printf("bytes=%zu parsed=%zu\n", len, off);
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: %s <ipv6[%%ifindex]> <port>\n", argv[0]);
        return 2;
    }
    int fd = connect_scoped(argv[1], atoi(argv[2]));
    if (fd < 0) {
        return 1;
    }
    const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    unsigned char settings[9] = {0, 0, 0, 4, 0, 0, 0, 0, 0};
    if (write(fd, preface, sizeof(preface) - 1) < 0 || write(fd, settings, sizeof(settings)) < 0) {
        perror("write");
        return 1;
    }

    unsigned char buf[8192];
    size_t used = 0;
    time_t deadline = time(NULL) + 3;
    while (time(NULL) < deadline) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
        if (select(fd + 1, &rfds, NULL, NULL, &tv) <= 0) {
            continue;
        }
        ssize_t n = read(fd, buf + used, sizeof(buf) - used);
        if (n <= 0) {
            break;
        }
        used += (size_t)n;
        if (used == sizeof(buf)) {
            break;
        }
    }
    dump_frames(buf, used);
    close(fd);
    return 0;
}
