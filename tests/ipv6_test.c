/*
 * c11-ios — tests/ipv6_test.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * IPv6/UDP framing: build, parse, checksum and address text.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ipv6.h"

static int failures;

static void check(int cond, const char *what) {
    if (!cond) {
        fprintf(stderr, "ipv6_test: FAIL %s\n", what);
        failures++;
    }
}

static uint32_t fold(uint32_t sum, const uint8_t *data, size_t len) {
    size_t i = 0;
    for (; i + 1 < len; i += 2) {
        sum += ((uint32_t)data[i] << 8) | data[i + 1];
    }
    if (i < len) {
        sum += (uint32_t)data[i] << 8;
    }
    while (sum >> 16) {
        sum = (sum & 0xffff) + (sum >> 16);
    }
    return sum;
}

/* The UDP checksum covers the IPv6 pseudo-header, not the IPv6 header: a valid
 * datagram folds to 0xffff. */
static uint16_t udp_checksum_sum(const uint8_t *packet, size_t len) {
    if (len < IPV6_HEADER_LEN + UDP_HEADER_LEN) {
        return 0;
    }
    size_t udp_len = ((size_t)packet[IPV6_HEADER_LEN + 4] << 8) | packet[IPV6_HEADER_LEN + 5];
    if (udp_len > len - IPV6_HEADER_LEN) {
        return 0;
    }
    uint32_t sum = 0;
    sum = fold(sum, packet + 8, 16);
    sum = fold(sum, packet + 24, 16);
    sum += (uint32_t)udp_len;
    sum += 17;
    sum = fold(sum, packet + IPV6_HEADER_LEN, udp_len);
    return (uint16_t)sum;
}

static void test_round_trip(void) {
    uint8_t src[16];
    uint8_t dst[16];
    check(ipv6_parse_text("fe80:0:0:0:1:2:3:4", src) == 0, "parse src");
    check(ipv6_parse_text("fe80:0:0:0:5:6:7:8", dst) == 0, "parse dst");

    uint8_t payload[] = {0x80, 0x60, 0x00, 0x01, 0xde, 0xad, 0xbe, 0xef};
    uint8_t packet[128];
    size_t len = ipv6_build_udp(packet, sizeof(packet), src, dst, 5000, 6000, payload,
                                sizeof(payload));
    check(len == IPV6_HEADER_LEN + UDP_HEADER_LEN + sizeof(payload), "packet length");
    check(packet[0] == 0x60, "version 6");
    check(packet[6] == IPV6_NEXT_UDP, "next header UDP");

    ipv6_udp_view view;
    check(ipv6_parse_udp(packet, len, &view) == 0, "parse own packet");
    check(memcmp(view.src, src, 16) == 0, "src address");
    check(memcmp(view.dst, dst, 16) == 0, "dst address");
    check(view.src_port == 5000 && view.dst_port == 6000, "ports");
    check(view.payload_len == sizeof(payload), "payload length");
    check(memcmp(view.payload, payload, sizeof(payload)) == 0, "payload bytes");
    check(udp_checksum_sum(packet, len) == 0xffff, "checksum is valid");
}

static void test_checksum_depends_on_payload(void) {
    uint8_t src[16] = {0};
    uint8_t dst[16] = {0};
    uint8_t packet_a[64];
    uint8_t packet_b[64];
    uint8_t a[] = {1, 2, 3, 4};
    uint8_t b[] = {1, 2, 3, 5};
    size_t la = ipv6_build_udp(packet_a, sizeof(packet_a), src, dst, 1, 2, a, sizeof(a));
    size_t lb = ipv6_build_udp(packet_b, sizeof(packet_b), src, dst, 1, 2, b, sizeof(b));
    check(la == lb && la > 0, "same size");
    check(udp_checksum_sum(packet_a, la) == 0xffff, "checksum a valid");
    check(udp_checksum_sum(packet_b, lb) == 0xffff, "checksum b valid");
    check(packet_a[IPV6_HEADER_LEN + 6] != packet_b[IPV6_HEADER_LEN + 6] ||
              packet_a[IPV6_HEADER_LEN + 7] != packet_b[IPV6_HEADER_LEN + 7],
          "checksum tracks the payload");
}

static void test_rejects(void) {
    uint8_t src[16] = {0};
    uint8_t dst[16] = {0};
    uint8_t payload[] = {1, 2, 3};
    uint8_t packet[64];
    ipv6_udp_view view;
    size_t len = ipv6_build_udp(packet, sizeof(packet), src, dst, 10, 20, payload,
                                sizeof(payload));
    check(ipv6_parse_udp(packet, len - 1, &view) == -1, "truncated packet rejected");
    check(ipv6_parse_udp(packet, 20, &view) == -1, "short header rejected");
    check(ipv6_parse_udp(NULL, len, &view) == -1, "NULL packet rejected");

    uint8_t not_ipv6[64];
    memcpy(not_ipv6, packet, len);
    not_ipv6[0] = 0x40;
    check(ipv6_parse_udp(not_ipv6, len, &view) == -1, "version 4 rejected");

    uint8_t not_udp[64];
    memcpy(not_udp, packet, len);
    not_udp[6] = 6; /* TCP */
    check(ipv6_parse_udp(not_udp, len, &view) == 1, "non-UDP reported, not an error");

    uint8_t bad_len[64];
    memcpy(bad_len, packet, len);
    bad_len[IPV6_HEADER_LEN + 4] = 0;
    bad_len[IPV6_HEADER_LEN + 5] = 4; /* UDP length below the header */
    check(ipv6_parse_udp(bad_len, len, &view) == -1, "bad UDP length rejected");

    check(ipv6_build_udp(packet, 16, src, dst, 1, 2, payload, sizeof(payload)) == 0,
          "small buffer rejected");
}

static void test_text(void) {
    uint8_t addr[16];
    char text[46];
    check(ipv6_parse_text("fe80::1", addr) == 0, "compressed form accepted");
    ipv6_text(addr, text);
    check(strcmp(text, "fe80:0:0:0:0:0:0:1") == 0, "compressed form expands");
    check(ipv6_parse_text("::1", addr) == 0, "bare loopback");
    check(ipv6_parse_text("fe80::1/64", addr) == 0, "prefix stripped");
    check(ipv6_parse_text("::", addr) == 0, "all zeros");
    check(ipv6_parse_text("fe80:0:0:0:0:0:0:1", addr) == 0, "expanded form");
    ipv6_text(addr, text);
    check(strcmp(text, "fe80:0:0:0:0:0:0:1") == 0, "text round trip");
    check(ipv6_parse_text("fe80:0:0:0:0:0:0", addr) == -1, "seven groups rejected");
    check(ipv6_parse_text("fe80:0:0:0:0:0:0:zz", addr) == -1, "bad hex rejected");
}

int main(void) {
    test_round_trip();
    test_checksum_depends_on_payload();
    test_rejects();
    test_text();
    if (failures != 0) {
        fprintf(stderr, "ipv6_test: %d failure(s)\n", failures);
        return 1;
    }
    printf("ipv6_test: ok\n");
    return 0;
}
