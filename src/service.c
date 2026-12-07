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
    tunnel_session tunnel;
    int fd;
};

rsd_service_conn *rsd_service_open(const char *udid, const char *service, char *err,
                                   size_t errlen) {
    rsd_service_conn *conn = calloc(1, sizeof(*conn));
    if (conn == NULL) {
        snprintf(err, errlen, "out of memory");
        return NULL;
    }
    conn->fd = -1;
    if (tunnel_open(udid, &conn->tunnel, err, errlen) != 0) {
        free(conn);
        return NULL;
    }
    if (tunnel_service_connect_raw(&conn->tunnel, service, &conn->fd, err, errlen) != 0) {
        tunnel_close(&conn->tunnel);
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
    tunnel_close(&conn->tunnel);
    free(conn);
}
