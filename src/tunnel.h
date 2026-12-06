/*
 * c11-ios — src/tunnel.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * One-stop helper used by the tools: open the native tunnel, discover the RSD
 * endpoint, and connect to a named service.
 */

#ifndef C11_IOS_TUNNEL_H
#define C11_IOS_TUNNEL_H

#include <stddef.h>
#include <stdint.h>

#include "remotepairing.h"
#include "rsd.h"

typedef struct {
    remotepairing_tunnel *rp;
    rsd_handshake rsd;
    char ip[64];
    uint8_t uuid[16];
} tunnel_session;

int tunnel_open(const char *udid, tunnel_session *out, char *err, size_t errlen);
int tunnel_service_connect(const tunnel_session *session, const char *service, int *fd, char *err,
                           size_t errlen);
/* Raw TCP to the service port, without the RemoteXPC init (DTX services). */
int tunnel_service_connect_raw(const tunnel_session *session, const char *service, int *fd,
                               char *err, size_t errlen);
void tunnel_close(tunnel_session *session);

#endif /* C11_IOS_TUNNEL_H */
