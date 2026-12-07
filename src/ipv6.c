/*
 * c11-ios — src/ipv6.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * IPv6/UDP framing for the media tunnel. The device pushes bare IPv6 packets
 * over a TCP stream; the payload is UDP with a checksum that the device
 * expects us to compute when we send RTCP back.
 */

#include "ipv6.h"

#include <stdio.h>
#include <string.h>

static uint16_t read_u16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static void write_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

/* checksum_fold adds a block to a running one's-complement sum. */
static uint32_t checksum_fold(uint32_t sum, const uint8_t *data, size_t len) {
    size_t i = 0;
    for (; i + 1 < len; i += 2) {
        sum += read_u16(data + i);
    }
    if (i < len) {
        sum += (uint32_t)data[i] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    return sum;
}

/* udp_checksum covers the IPv6 pseudo-header, the UDP header and the payload. */
static uint16_t udp_checksum(const uint8_t src[16], const uint8_t dst[16],
                             const uint8_t *udp, size_t udp_len) {
    uint32_t sum = 0;
    sum = checksum_fold(sum, src, 16);
    sum = checksum_fold(sum, dst, 16);
    sum += (uint32_t)(udp_len >> 16);
    sum += (uint32_t)(udp_len & 0xffff);
    sum += IPV6_NEXT_UDP;
    /* The checksum field itself must read as zero. */
    uint8_t header[8];
    memcpy(header, udp, 8);
    header[6] = 0;
    header[7] = 0;
    sum = checksum_fold(sum, header, 8);
    sum = checksum_fold(sum, udp + 8, udp_len - 8);
    uint16_t result = (uint16_t)~sum;
    return result == 0 ? 0xffff : result;
}

int ipv6_parse_udp(const uint8_t *packet, size_t len, ipv6_udp_view *out) {
    if (packet == NULL || out == NULL || len < IPV6_HEADER_LEN) {
        return -1;
    }
    if ((packet[0] >> 4) != 6) {
        return -1;
    }
    size_t payload_len = read_u16(packet + 4);
    if (payload_len > len - IPV6_HEADER_LEN) {
        return -1;
    }
    if (packet[6] != IPV6_NEXT_UDP) {
        return 1;
    }
    if (payload_len < UDP_HEADER_LEN) {
        return -1;
    }
    const uint8_t *udp = packet + IPV6_HEADER_LEN;
    size_t udp_len = read_u16(udp + 4);
    if (udp_len < UDP_HEADER_LEN || udp_len > payload_len) {
        return -1;
    }
    memcpy(out->src, packet + 8, 16);
    memcpy(out->dst, packet + 24, 16);
    out->src_port = read_u16(udp);
    out->dst_port = read_u16(udp + 2);
    out->payload = udp + UDP_HEADER_LEN;
    out->payload_len = udp_len - UDP_HEADER_LEN;
    return 0;
}

size_t ipv6_build_udp(uint8_t *out, size_t cap, const uint8_t src[16], const uint8_t dst[16],
                      uint16_t src_port, uint16_t dst_port, const uint8_t *payload,
                      size_t payload_len) {
    if (out == NULL || src == NULL || dst == NULL) {
        return 0;
    }
    if (payload_len > 65535 - UDP_HEADER_LEN) {
        return 0;
    }
    size_t udp_len = UDP_HEADER_LEN + payload_len;
    size_t total = IPV6_HEADER_LEN + udp_len;
    if (total > cap) {
        return 0;
    }
    memset(out, 0, IPV6_HEADER_LEN + UDP_HEADER_LEN);
    out[0] = 0x60; /* version 6, no traffic class or flow label */
    write_u16(out + 4, (uint16_t)udp_len);
    out[6] = IPV6_NEXT_UDP;
    out[7] = 64; /* hop limit */
    memcpy(out + 8, src, 16);
    memcpy(out + 24, dst, 16);
    uint8_t *udp = out + IPV6_HEADER_LEN;
    write_u16(udp, src_port);
    write_u16(udp + 2, dst_port);
    write_u16(udp + 4, (uint16_t)udp_len);
    if (payload_len > 0 && payload != NULL) {
        memcpy(udp + UDP_HEADER_LEN, payload, payload_len);
    }
    write_u16(udp + 6, udp_checksum(src, dst, udp, udp_len));
    return total;
}

void ipv6_text(const uint8_t addr[16], char out[46]) {
    if (addr == NULL || out == NULL) {
        return;
    }
    snprintf(out, 46, "%x:%x:%x:%x:%x:%x:%x:%x", read_u16(addr), read_u16(addr + 2),
             read_u16(addr + 4), read_u16(addr + 6), read_u16(addr + 8), read_u16(addr + 10),
             read_u16(addr + 12), read_u16(addr + 14));
}

int ipv6_parse_text(const char *text, uint8_t out[16]) {
    if (text == NULL || out == NULL) {
        return -1;
    }
    char buf[64];
    size_t n = 0;
    while (text[n] != '\0' && text[n] != '/' && n + 1 < sizeof(buf)) {
        buf[n] = text[n];
        n++;
    }
    if (text[n] != '\0' && text[n] != '/') {
        return -1;
    }
    buf[n] = '\0';

    uint16_t groups[8] = {0};
    int count = 0;
    int gap = -1;
    const char *p = buf;
    if (p[0] == ':' && p[1] == ':') {
        gap = 0;
        p += 2;
    }
    while (*p != '\0') {
        unsigned value = 0;
        int digits = 0;
        while (*p != '\0' && *p != ':') {
            int digit;
            char c = *p;
            if (c >= '0' && c <= '9') {
                digit = c - '0';
            } else if (c >= 'a' && c <= 'f') {
                digit = c - 'a' + 10;
            } else if (c >= 'A' && c <= 'F') {
                digit = c - 'A' + 10;
            } else {
                return -1;
            }
            value = (value << 4) | (unsigned)digit;
            if (value > 0xffff) {
                return -1;
            }
            digits++;
            p++;
        }
        if (digits == 0 || count >= 8) {
            return -1;
        }
        groups[count++] = (uint16_t)value;
        if (*p == '\0') {
            break;
        }
        p++; /* skip ':' */
        if (*p == ':') {
            if (gap >= 0) {
                return -1;
            }
            gap = count;
            p++;
        }
    }

    uint16_t final[8] = {0};
    if (gap < 0) {
        if (count != 8) {
            return -1;
        }
        for (int i = 0; i < 8; i++) {
            final[i] = groups[i];
        }
    } else {
        int zeros = 8 - count;
        if (zeros <= 0) {
            return -1;
        }
        for (int i = 0; i < gap; i++) {
            final[i] = groups[i];
        }
        for (int i = 0; i < count - gap; i++) {
            final[gap + zeros + i] = groups[gap + i];
        }
    }
    for (int i = 0; i < 8; i++) {
        write_u16(out + i * 2, final[i]);
    }
    return 0;
}
