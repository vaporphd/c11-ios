/*
 * c11-ios — src/service.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include "service.h"

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "tunnel.h"

struct rsd_service_conn {
    tunnel_session owned;
    tunnel_session *tunnel;
    int fd;
    int owns_tunnel;
};

rsd_service_conn *rsd_service_open(const char *udid, const char *service, char *err,
                                   size_t errlen) {
    rsd_service_conn *conn = calloc(1, sizeof(*conn));
    if (conn == NULL) {
        snprintf(err, errlen, "out of memory");
        return NULL;
    }
    conn->fd = -1;
    conn->owns_tunnel = 1;
    if (tunnel_open(udid, &conn->owned, err, errlen) != 0) {
        free(conn);
        return NULL;
    }
    conn->tunnel = &conn->owned;
    if (tunnel_service_connect_raw(conn->tunnel, service, &conn->fd, err, errlen) != 0) {
        tunnel_close(&conn->owned);
        free(conn);
        return NULL;
    }
    return conn;
}

rsd_service_conn *rsd_service_open_on_tunnel(tunnel_session *tunnel, const char *service,
                                             char *err, size_t errlen) {
    if (tunnel == NULL) {
        snprintf(err, errlen, "service: no tunnel");
        return NULL;
    }
    rsd_service_conn *conn = calloc(1, sizeof(*conn));
    if (conn == NULL) {
        snprintf(err, errlen, "out of memory");
        return NULL;
    }
    conn->fd = -1;
    conn->tunnel = tunnel;
    if (tunnel_service_connect_raw(tunnel, service, &conn->fd, err, errlen) != 0) {
        free(conn);
        return NULL;
    }
    return conn;
}

int rsd_service_fd(const rsd_service_conn *conn) { return conn != NULL ? conn->fd : -1; }

void rsd_service_close(rsd_service_conn *conn) {
    if (conn == NULL) {
        return;
    }
    if (conn->fd >= 0) {
        close(conn->fd);
    }
    if (conn->owns_tunnel) {
        tunnel_close(&conn->owned);
    }
    free(conn);
}
