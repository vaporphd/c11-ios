/*
 * c11-ios — src/service.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * A raw TCP connection to one RSD service over the native tunnel. Callers
 * speak the service protocol themselves (RemoteXPC, DTX, AFC, ...).
 */

#ifndef C11_IOS_SERVICE_H
#define C11_IOS_SERVICE_H

#include <stddef.h>

#include "tunnel.h"

typedef struct rsd_service_conn rsd_service_conn;

rsd_service_conn *rsd_service_open(const char *udid, const char *service, char *err,
                                   size_t errlen);

/* Same, over a tunnel the caller owns; closing the service leaves it open. */
rsd_service_conn *rsd_service_open_on_tunnel(tunnel_session *tunnel, const char *service,
                                             char *err, size_t errlen);
int rsd_service_fd(const rsd_service_conn *conn);
void rsd_service_close(rsd_service_conn *conn);

#endif /* C11_IOS_SERVICE_H */
