/*
 * c11-ios — src/ustun.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * The CoreDeviceProxy packet tunnel and its UDP endpoints. The device pushes
 * bare IPv6 packets over a TLS stream; this module frames them, demultiplexes
 * UDP by local port, and sends replies as IPv6/UDP with a computed checksum.
 * Only UDP is implemented: services go over RSD, so TCP is never needed here.
 */

#ifndef C11_IOS_USTUN_H
#define C11_IOS_USTUN_H

#include <stddef.h>
#include <stdint.h>

#include "c11_ios.h"

#define C11_IOS_ADDR_MAX 46

typedef struct c11_ios_ustun c11_ios_ustun;
typedef struct c11_ios_udp c11_ios_udp;

typedef struct {
    char client[C11_IOS_ADDR_MAX];
    char server[C11_IOS_ADDR_MAX];
    int mtu;
} ustun_handshake_reply;

/* ustun_parse_handshake extracts the addresses from the proxy's JSON reply.
 * Exposed for tests; the tunnel calls it after the preamble. */
int ustun_parse_handshake(const char *json, size_t len, ustun_handshake_reply *out, char *err,
                          size_t errlen);

int ustun_open(c11_ios *ios, const char *udid, c11_ios_ustun **out, char *err, size_t errlen);
const char *ustun_client_addr(c11_ios_ustun *tun);
const char *ustun_server_addr(c11_ios_ustun *tun);
void ustun_close(c11_ios_ustun *tun);

/* ustun_udp_open binds a local port (0 picks a free one). */
int ustun_udp_open(c11_ios_ustun *tun, uint16_t port, c11_ios_udp **out, char *err,
                   size_t errlen);
uint16_t ustun_udp_port(c11_ios_udp *sock);
/* ustun_udp_recv waits up to timeout_ms (negative: forever) for one datagram. */
int ustun_udp_recv(c11_ios_udp *sock, uint8_t *buf, size_t cap, size_t *got, char *src,
                   size_t srclen, uint16_t *src_port, int timeout_ms);
/* ustun_udp_send writes one datagram to the given address and port. */
int ustun_udp_send(c11_ios_udp *sock, const uint8_t *buf, size_t len, const char *dst,
                   uint16_t dst_port);
/* ustun_udp_drops counts datagrams dropped because the queue was full. */
uint64_t ustun_udp_drops(c11_ios_udp *sock);
void ustun_udp_close(c11_ios_udp *sock);

/* ustun_failed reports whether the reader stopped; the reason lands in err. */
int ustun_failed(c11_ios_ustun *tun, char *err, size_t errlen);

#endif /* C11_IOS_USTUN_H */
