/*
 * c11-ios — tests/rtp_test.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * RTP depacketizer: single NAL, STAP-A, FU-A, timestamp-cut access units,
 * Apple's avcC parameter-set packet and malformed input.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "c11_rtp.h"

static int failures;

static void check(int cond, const char *what) {
    if (!cond) {
        fprintf(stderr, "rtp_test: FAIL %s\n", what);
        failures++;
    }
}

static int has_annexb(const c11_ios_rtp_au *au, const uint8_t *nal, size_t len) {
    if (au->len < 4 + len) {
        return 0;
    }
    for (size_t i = 0; i + 4 + len <= au->len; i++) {
        if (au->data[i] == 0 && au->data[i + 1] == 0 && au->data[i + 2] == 0 &&
            au->data[i + 3] == 1 && memcmp(au->data + i + 4, nal, len) == 0) {
            return 1;
        }
    }
    return 0;
}

static uint16_t seq_counter;

static size_t make_rtp(uint8_t *out, int marker, uint32_t ts, const uint8_t *payload,
                       size_t len) {
    memset(out, 0, 12);
    out[0] = 0x80; /* version 2, no padding, no extension, no CSRC */
    out[1] = (uint8_t)((marker ? 0x80 : 0x00) | 96);
    out[2] = (uint8_t)(seq_counter >> 8);
    out[3] = (uint8_t)(seq_counter & 0xff);
    seq_counter++;
    out[4] = (uint8_t)(ts >> 24);
    out[5] = (uint8_t)(ts >> 16);
    out[6] = (uint8_t)(ts >> 8);
    out[7] = (uint8_t)ts;
    out[8] = 0xde;
    out[9] = 0xad;
    out[10] = 0xbe;
    out[11] = 0xef;
    memcpy(out + 12, payload, len);
    return 12 + len;
}

static void test_single_nal(void) {
    uint8_t packet[64];
    uint8_t payload[] = {0x41, 0x9a, 0x01, 0x02, 0x03}; /* non-IDR slice */
    size_t len = make_rtp(packet, 1, 9000, payload, sizeof(payload));
    c11_ios_rtp *rtp = c11_ios_rtp_new();
    c11_ios_rtp_au au = {0};
    check(c11_ios_rtp_push(rtp, packet, len, &au) == 1, "single NAL completes the AU");
    check(au.timestamp == 9000, "timestamp copied");
    check(au.keyframe == 0, "slice is not a keyframe");
    check(au.len == 4 + sizeof(payload), "annexb length");
    check(has_annexb(&au, payload, sizeof(payload)), "annexb payload");
    c11_ios_rtp_free(rtp);
}

static void test_fu_a(void) {
    uint8_t nal[] = {0x65, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66}; /* IDR + body */
    uint8_t packet[64];
    c11_ios_rtp *rtp = c11_ios_rtp_new();
    c11_ios_rtp_au au = {0};

    uint8_t frag[8];
    frag[0] = 0x7c; /* FU indicator: type 28, nri 3 */
    frag[1] = 0x85; /* start bit + type 5 */
    memcpy(frag + 2, nal + 1, 2);
    size_t len = make_rtp(packet, 0, 7000, frag, 4);
    check(c11_ios_rtp_push(rtp, packet, len, &au) == 0, "first fragment waits");

    frag[1] = 0x05; /* middle fragment, no start/end */
    memcpy(frag + 2, nal + 3, 2);
    len = make_rtp(packet, 0, 7000, frag, 4);
    check(c11_ios_rtp_push(rtp, packet, len, &au) == 0, "middle fragment waits");

    frag[1] = 0x45; /* end bit + type 5 */
    memcpy(frag + 2, nal + 5, 2);
    len = make_rtp(packet, 1, 7000, frag, 4);
    check(c11_ios_rtp_push(rtp, packet, len, &au) == 1, "last fragment completes the AU");
    check(au.keyframe == 1, "FU-A IDR is a keyframe");
    check(au.len == 4 + sizeof(nal), "reassembled length");
    check(has_annexb(&au, nal, sizeof(nal)), "reassembled NAL");
    c11_ios_rtp_free(rtp);
}

static void test_stap_a(void) {
    uint8_t sps[] = {0x67, 0x42, 0xc0, 0x1f};
    uint8_t pps[] = {0x68, 0xce, 0x3c, 0x80};
    uint8_t idr[] = {0x65, 0x88, 0x84};
    uint8_t payload[64];
    size_t off = 0;
    payload[off++] = 24; /* STAP-A */
    uint8_t *groups[] = {sps, pps, idr};
    size_t lens[] = {sizeof(sps), sizeof(pps), sizeof(idr)};
    for (int i = 0; i < 3; i++) {
        payload[off++] = (uint8_t)(lens[i] >> 8);
        payload[off++] = (uint8_t)lens[i];
        memcpy(payload + off, groups[i], lens[i]);
        off += lens[i];
    }
    uint8_t packet[128];
    size_t len = make_rtp(packet, 1, 3000, payload, off);
    c11_ios_rtp *rtp = c11_ios_rtp_new();
    c11_ios_rtp_au au = {0};
    check(c11_ios_rtp_push(rtp, packet, len, &au) == 1, "STAP-A completes the AU");
    check(au.keyframe == 1, "STAP-A with IDR is a keyframe");
    check(has_annexb(&au, idr, sizeof(idr)), "IDR present");
    check(has_annexb(&au, sps, sizeof(sps)), "SPS prepended to the keyframe");
    check(has_annexb(&au, pps, sizeof(pps)), "PPS prepended to the keyframe");

    size_t sps_len = 0;
    const uint8_t *cached = c11_ios_rtp_sps(rtp, &sps_len);
    check(cached != NULL && sps_len == sizeof(sps) && memcmp(cached, sps, sps_len) == 0,
          "SPS cached");
    c11_ios_rtp_free(rtp);
}

static void test_timestamp_cut(void) {
    uint8_t packet[64];
    uint8_t first[] = {0x41, 0x01};
    uint8_t second[] = {0x41, 0x02};
    c11_ios_rtp *rtp = c11_ios_rtp_new();
    c11_ios_rtp_au au = {0};

    size_t len = make_rtp(packet, 0, 1000, first, sizeof(first));
    check(c11_ios_rtp_push(rtp, packet, len, &au) == 0, "no marker, no AU yet");

    len = make_rtp(packet, 0, 2000, second, sizeof(second));
    check(c11_ios_rtp_push(rtp, packet, len, &au) == 1, "new timestamp completes the old AU");
    check(au.timestamp == 1000, "old AU keeps its timestamp");
    check(has_annexb(&au, first, sizeof(first)), "old AU carries the first slice");
    check(!has_annexb(&au, second, sizeof(second)), "new slice not in the old AU");
    c11_ios_rtp_free(rtp);
}

static void test_avcc_config(void) {
    uint8_t sps[] = {0x67, 0x42, 0xc0, 0x1f};
    uint8_t pps[] = {0x68, 0xce, 0x3c, 0x80};
    uint8_t body[64];
    size_t n = 0;
    body[n++] = 1;    /* configurationVersion */
    body[n++] = 0x42; /* profile */
    body[n++] = 0xc0; /* compatibility */
    body[n++] = 0x1f; /* level */
    body[n++] = 0xff; /* lengthSizeMinusOne */
    body[n++] = 0xe1; /* numSPS = 1 */
    body[n++] = 0;
    body[n++] = (uint8_t)sizeof(sps);
    memcpy(body + n, sps, sizeof(sps));
    n += sizeof(sps);
    body[n++] = 1; /* numPPS */
    body[n++] = 0;
    body[n++] = (uint8_t)sizeof(pps);
    memcpy(body + n, pps, sizeof(pps));
    n += sizeof(pps);

    uint8_t payload[128];
    size_t off = 0;
    payload[off++] = 0x92;
    payload[off++] = 0xe6;
    payload[off++] = 0xc0;
    payload[off++] = 0xa3;
    size_t start = off;
    size_t size = 4 + 4 + n; /* size field + "avcC" + body */
    payload[off++] = (uint8_t)(size >> 24);
    payload[off++] = (uint8_t)(size >> 16);
    payload[off++] = (uint8_t)(size >> 8);
    payload[off++] = (uint8_t)size;
    memcpy(payload + off, "avcC", 4);
    off += 4;
    memcpy(payload + off, body, n);
    off += n;
    (void)start;

    uint8_t packet[256];
    size_t len = make_rtp(packet, 0, 100, payload, off);
    check(c11_ios_rtp_is_config(packet, len) == 1, "config packet detected");

    c11_ios_rtp *rtp = c11_ios_rtp_new();
    c11_ios_rtp_au au = {0};
    check(c11_ios_rtp_push(rtp, packet, len, &au) == 0, "config packet yields no AU");
    size_t sps_len = 0;
    const uint8_t *cached = c11_ios_rtp_sps(rtp, &sps_len);
    check(cached != NULL && sps_len == sizeof(sps) && memcmp(cached, sps, sps_len) == 0,
          "avcC SPS parsed");

    uint8_t idr[] = {0x65, 0x01, 0x02};
    len = make_rtp(packet, 1, 200, idr, sizeof(idr));
    check(c11_ios_rtp_push(rtp, packet, len, &au) == 1, "IDR after avcC completes");
    check(au.keyframe == 1 && has_annexb(&au, sps, sizeof(sps)), "SPS applies to IDR");
    c11_ios_rtp_free(rtp);
}

/* A packet can close the previous AU and complete a new one at once: the
 * depacketizer must return them in order, one per push. */
static void test_two_per_push(void) {
    uint8_t packet[64];
    uint8_t a[] = {0x41, 0x0a};
    uint8_t b[] = {0x41, 0x0b};
    uint8_t c[] = {0x41, 0x0c};
    c11_ios_rtp *rtp = c11_ios_rtp_new();
    c11_ios_rtp_au au = {0};

    size_t len = make_rtp(packet, 0, 1000, a, sizeof(a));
    check(c11_ios_rtp_push(rtp, packet, len, &au) == 0, "first AU stays open");

    len = make_rtp(packet, 1, 2000, b, sizeof(b));
    check(c11_ios_rtp_push(rtp, packet, len, &au) == 1, "cut returns the first AU");
    check(au.timestamp == 1000 && has_annexb(&au, a, sizeof(a)), "first AU by timestamp");
    check(!has_annexb(&au, b, sizeof(b)), "second AU held back");

    len = make_rtp(packet, 1, 3000, c, sizeof(c));
    check(c11_ios_rtp_push(rtp, packet, len, &au) == 1, "held AU is returned next");
    check(au.timestamp == 2000 && has_annexb(&au, b, sizeof(b)), "second AU in order");
    check(!has_annexb(&au, c, sizeof(c)), "third AU held back");
    c11_ios_rtp_free(rtp);
}

static void test_malformed(void) {
    uint8_t packet[16];
    c11_ios_rtp *rtp = c11_ios_rtp_new();
    c11_ios_rtp_au au = {0};
    uint8_t payload[] = {0x41, 0x01};
    memset(packet, 0, sizeof(packet));
    check(c11_ios_rtp_push(NULL, packet, 12, &au) == -1, "NULL depacketizer rejected");
    check(c11_ios_rtp_push(rtp, NULL, 12, &au) == -1, "NULL packet rejected");
    check(c11_ios_rtp_push(rtp, packet, 5, &au) == -1, "short packet rejected");
    packet[0] = 0x40; /* version 1 */
    size_t len = make_rtp(packet, 1, 1, payload, sizeof(payload));
    packet[0] = 0x40;
    check(c11_ios_rtp_push(rtp, packet, len, &au) == -1, "bad RTP version rejected");
    check(c11_ios_rtp_is_config(packet, len) == 0, "short config check is false");
    c11_ios_rtp_free(rtp);
}

int main(void) {
    test_single_nal();
    test_fu_a();
    test_stap_a();
    test_timestamp_cut();
    test_avcc_config();
    test_two_per_push();
    test_malformed();
    if (failures != 0) {
        fprintf(stderr, "rtp_test: %d failure(s)\n", failures);
        return 1;
    }
    printf("rtp_test: ok\n");
    return 0;
}
