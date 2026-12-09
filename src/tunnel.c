/*
 * c11-ios — src/tunnel.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include "tunnel.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static int connect_host(const char *host, int port) {
    struct sockaddr_in6 sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin6_family = AF_INET6;
    sa.sin6_port = htons((uint16_t)port);
    if (inet_pton(AF_INET6, host, &sa.sin6_addr) != 1) {
        return -1;
    }
    int fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return -1;
    }
    int one = 1;
    /* A peer that vanishes mid-write must surface as an error, not SIGPIPE. */
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    /* A dead tunnel must not hold an XPC write for seconds: the control API
     * serialises HID calls, so one stuck write stalls every touch behind it. */
    struct timeval timeout = {2, 0};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    return fd;
}

/* Ports discovered for the current tunnel address. nettop takes about a
 * second and only the first open per address needs it: a reconnect tries the
 * cached ports first and falls back to discovery if none answers. */
static pthread_mutex_t port_cache_mu = PTHREAD_MUTEX_INITIALIZER;
static char port_cache_ip[64];
static int port_cache_ports[16];
static int port_cache_count;

static int try_port(const char *ip, int port, const uint8_t uuid[16], rsd_handshake *hs,
                    char *err, size_t errlen) {
    int fd = connect_host(ip, port);
    if (fd < 0) {
        return -1;
    }
    int rc = rsd_handshake_from_fd_uuid(fd, uuid, hs, err, errlen);
    close(fd);
    return rc;
}

static int cached_ports(const char *ip, int *out, int max) {
    pthread_mutex_lock(&port_cache_mu);
    int n = 0;
    if (strcmp(port_cache_ip, ip) == 0) {
        n = port_cache_count < max ? port_cache_count : max;
        memcpy(out, port_cache_ports, (size_t)n * sizeof(int));
    }
    pthread_mutex_unlock(&port_cache_mu);
    return n;
}

static void remember_ports(const char *ip, const int *ports, int count) {
    pthread_mutex_lock(&port_cache_mu);
    snprintf(port_cache_ip, sizeof(port_cache_ip), "%s", ip);
    if (count > 16) {
        count = 16;
    }
    memcpy(port_cache_ports, ports, (size_t)count * sizeof(int));
    port_cache_count = count;
    pthread_mutex_unlock(&port_cache_mu);
}

/* The RSD port is remoted's established connection on the tunnel, not fixed. */
static int discover_rsd(const char *ip, const uint8_t uuid[16], rsd_handshake *hs, char *err,
                        size_t errlen) {
    int ports[16];
    int cached = cached_ports(ip, ports, 16);
    for (int i = 0; i < cached; i++) {
        if (try_port(ip, ports[i], uuid, hs, err, errlen) == 0) {
            return 0;
        }
    }
    int count = remotepairing_find_ports(ip, ports, 16);
    if (count <= 0) {
        snprintf(err, errlen, "no RSD port on tunnel %s", ip);
        return -1;
    }
    for (int i = 0; i < count; i++) {
        if (try_port(ip, ports[i], uuid, hs, err, errlen) == 0) {
            remember_ports(ip, ports, count);
            return 0;
        }
    }
    snprintf(err, errlen, "no RSD port answered on %s", ip);
    return -1;
}

int tunnel_open(const char *udid, tunnel_session *out, char *err, size_t errlen) {
    memset(out, 0, sizeof(*out));
    if (rsd_remoted_uuid(out->uuid) != 0 && rsd_default_uuid(out->uuid) != 0) {
        snprintf(err, errlen, "cannot derive a handshake uuid");
        return -1;
    }
    out->rp = remotepairing_open(udid, err, errlen);
    if (out->rp == NULL) {
        return -1;
    }
    snprintf(out->ip, sizeof(out->ip), "%s", remotepairing_tunnel_ip(out->rp));
    if (discover_rsd(out->ip, out->uuid, &out->rsd, err, errlen) != 0) {
        tunnel_close(out);
        return -1;
    }
    return 0;
}

int tunnel_service_connect(const tunnel_session *session, const char *service, int *fd, char *err,
                           size_t errlen) {
    uint32_t port = rsd_service_port(&session->rsd, service);
    if (port == 0) {
        snprintf(err, errlen, "%s is not offered by the device", service);
        return -1;
    }
    int sock = connect_host(session->ip, (int)port);
    if (sock < 0) {
        snprintf(err, errlen, "connect %s: %s", service, strerror(errno));
        return -1;
    }
    if (rsd_connection_open(sock, session->uuid, err, errlen) != 0) {
        close(sock);
        return -1;
    }
    *fd = sock;
    return 0;
}

int tunnel_service_connect_raw(const tunnel_session *session, const char *service, int *fd,
                               char *err, size_t errlen) {
    uint32_t port = rsd_service_port(&session->rsd, service);
    if (port == 0) {
        snprintf(err, errlen, "%s is not offered by the device", service);
        return -1;
    }
    int sock = connect_host(session->ip, (int)port);
    if (sock < 0) {
        snprintf(err, errlen, "connect %s: %s", service, strerror(errno));
        return -1;
    }
    *fd = sock;
    return 0;
}

void tunnel_close(tunnel_session *session) {
    remotepairing_close(session->rp);
    session->rp = NULL;
}
