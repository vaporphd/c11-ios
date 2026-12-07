/*
 * c11-ios — src/ipv6.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Minimal IPv6/UDP framing for the CoreDeviceProxy packet tunnel. The media
 * path only needs UDP endpoints, so this is a parser and a builder rather than
 * a network stack: no reassembly, no extension-header chains, no TCP.
 */

#ifndef C11_IOS_IPV6_H
#define C11_IOS_IPV6_H

#include <stddef.h>
#include <stdint.h>

enum {
    IPV6_HEADER_LEN = 40,
    UDP_HEADER_LEN = 8,
    IPV6_NEXT_UDP = 17,
};

typedef struct {
    uint8_t src[16];
    uint8_t dst[16];
    uint16_t src_port;
    uint16_t dst_port;
    const uint8_t *payload;
    size_t payload_len;
} ipv6_udp_view;

/* ipv6_parse_udp reads one IPv6 packet. Returns 0 for a UDP datagram, 1 for a
 * well-formed packet that is not UDP (the caller skips it) and -1 when the
 * packet is malformed. */
int ipv6_parse_udp(const uint8_t *packet, size_t len, ipv6_udp_view *out);

/* ipv6_build_udp writes an IPv6/UDP packet with a correct checksum. Returns the
 * packet length, or 0 when the buffer is too small or the payload exceeds
 * 65535 - 8. */
size_t ipv6_build_udp(uint8_t *out, size_t cap, const uint8_t src[16], const uint8_t dst[16],
                      uint16_t src_port, uint16_t dst_port, const uint8_t *payload,
                      size_t payload_len);

/* ipv6_text renders 16 raw bytes as a compressed-free textual address. */
void ipv6_text(const uint8_t addr[16], char out[46]);

/* ipv6_parse_text parses an address the device reports (no zone, no prefix).
 * Returns 0 on success. */
int ipv6_parse_text(const char *text, uint8_t out[16]);

#endif /* C11_IOS_IPV6_H */
