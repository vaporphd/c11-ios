/*
 * c11-ios — src/remotepairing.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * macOS-only access to the iOS 17+ developer tunnel through the system
 * `com.apple.CoreDevice.remotepairingd` service. No root and no entitlement:
 * the daemon hands out the device's tunnel address and an assertion that keeps
 * the tunnel alive for as long as we hold it.
 */

#ifndef C11_IOS_REMOTEPAIRING_H
#define C11_IOS_REMOTEPAIRING_H

#include <stddef.h>

typedef struct remotepairing_tunnel remotepairing_tunnel;

/* Opens the tunnel for one UDID. Returns NULL and fills err on failure. */
remotepairing_tunnel *remotepairing_open(const char *udid, char *err, size_t errlen);

/* The tunnel address; valid until remotepairing_close. */
const char *remotepairing_tunnel_ip(const remotepairing_tunnel *tunnel);

/* Candidate in-tunnel RSD ports (remoted's established connections). */
int remotepairing_find_ports(const char *tunnel_ip, int *ports, size_t max);

/* Releases the assertion and the daemon connections. */
void remotepairing_close(remotepairing_tunnel *tunnel);

#endif /* C11_IOS_REMOTEPAIRING_H */
