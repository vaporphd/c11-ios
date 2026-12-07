/*
 * c11-ios — src/dtx.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Minimal DTX client: the binary RPC protocol behind Instruments and the
 * accessibility audit daemon. Covers the capability handshake, channel
 * opening and selector invocation with primitive arguments.
 */

#ifndef C11_IOS_DTX_H
#define C11_IOS_DTX_H

#include <stddef.h>
#include <stdint.h>

#include "bplist.h"

typedef struct dtx_conn dtx_conn;

/* A primitive DTX argument. */
typedef enum { DTX_ARG_INT32, DTX_ARG_INT64, DTX_ARG_STRING, DTX_ARG_BYTES } dtx_arg_kind;

typedef struct {
    dtx_arg_kind kind;
    int64_t integer;
    const char *string;
    const uint8_t *bytes;
    size_t bytes_len;
} dtx_arg;

/* Connects to an already-started service port. checkin performs the
 * RSDCheckin plist exchange that ".shim.remote" services require; native
 * RemoteXPC-era services such as dtservicehub do not. */
dtx_conn *dtx_connect(const char *host, int port, int checkin, char *err, size_t errlen);

/* The two framed plists (.shim.remote services) a raw RSD connection needs. */
int dtx_rsd_checkin(int fd, char *err, size_t errlen);
void dtx_close(dtx_conn *conn);

/* Opens a named service channel; returns its code or -1. */
int dtx_open_channel(dtx_conn *conn, const char *identifier, char *err, size_t errlen);

/* Sends a selector without waiting for a reply (notifications). */
int dtx_send(dtx_conn *conn, int channel, const char *selector, const dtx_arg *args,
             size_t arg_count, char *err, size_t errlen);

/* Waits for a device-initiated DISPATCH with the given selector and returns
 * its first argument (unarchived when possible). */
bpl_value *dtx_wait_event(dtx_conn *conn, const char *selector, char *err, size_t errlen);

/* Waits for the same dispatch but returns the first argument as raw bytes
 * (a PrimitiveBuffer), without unarchiving it. The caller frees *out. */
int dtx_wait_event_raw(dtx_conn *conn, const char *selector, uint8_t **out, size_t *outlen,
                       char *err, size_t errlen);

/* Invokes a selector. The reply payload is unarchived when possible; the
 * caller frees it with bpl_value_free. */
bpl_value *dtx_invoke(dtx_conn *conn, int channel, const char *selector, const dtx_arg *args,
                      size_t arg_count, char *err, size_t errlen);

#endif /* C11_IOS_DTX_H */
