/*
 * c11-ios — src/rsd.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Remote service discovery (RSD): an HTTP/2 connection to the device's RSD
 * port, where the device pushes an XPC Handshake message with the UDID and the
 * service-to-port table.
 */

#ifndef C11_IOS_RSD_H
#define C11_IOS_RSD_H

#include <stddef.h>
#include <stdint.h>

#include "xpc.h"

#define RSD_MAX_SERVICES 512
#define RSD_NAME_LEN 256
#define RSD_UDID_LEN 128

typedef struct {
    char name[RSD_NAME_LEN];
    uint32_t port;
} rsd_service;

typedef struct {
    char udid[RSD_UDID_LEN];
    rsd_service services[RSD_MAX_SERVICES];
    size_t service_count;
} rsd_handshake;

/* rsd_handshake_from_fd speaks HTTP/2 on an already connected socket. */
int rsd_handshake_from_fd(int fd, rsd_handshake *out, char *err, size_t errlen);

/* Same, presenting a specific handshake UUID (needed on remoted's tunnel). */
int rsd_handshake_from_fd_uuid(int fd, const uint8_t uuid[16], rsd_handshake *out, char *err,
                               size_t errlen);

/* rsd_connection_open performs the HTTP/2 init used by RSD and its services. */
int rsd_connection_open(int fd, const uint8_t uuid[16], char *err, size_t errlen);

/* rsd_send writes one complete RemoteXPC wrapper without waiting for a reply. */
int rsd_send(int fd, const uint8_t *frame, size_t frame_len, char *err, size_t errlen);

/* rsd_request sends one complete RemoteXPC wrapper frame and returns the first
 * non-empty dictionary reply. The caller frees reply with xpc_free_message. */
int rsd_request(int fd, const uint8_t *frame, size_t frame_len, xpc_message *reply, char *err,
                size_t errlen);

/* Host id (uuid3 of the hostname) and the UUID the host remoted presents. */
int rsd_default_uuid(uint8_t out[16]);
int rsd_remoted_uuid(uint8_t out[16]);

/* rsd_service_port returns 0 when the service is absent. */
uint32_t rsd_service_port(const rsd_handshake *h, const char *name);

#endif /* C11_IOS_RSD_H */
