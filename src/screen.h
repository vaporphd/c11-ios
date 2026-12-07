/*
 * c11-ios — src/screen.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * The device screen stream in C: open the display service, start the media
 * stream into our UDP port on the packet tunnel, receive RTP, depacketize it
 * into Annex-B access units and keep the stream alive with RTCP.
 */

#ifndef C11_IOS_SCREEN_H
#define C11_IOS_SCREEN_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#include "c11_ios.h"
#include "c11_rtp.h"
#include "tunnel.h"
#include "ustun.h"

typedef struct {
    char source_ip[C11_IOS_ADDR_MAX];
    uint16_t source_port;
    char dest_ip[C11_IOS_ADDR_MAX];
    uint16_t dest_port;
    int payload_type;
    uint32_t device_ssrc;
    uint32_t host_ssrc;
    int framerate;
    int rtcp_enabled;
    int rtcp_interval_seconds;
} screen_stream_config;

struct c11_ios_screen {
    c11_ios *ios;
    tunnel_session tunnel;
    int service_fd;
    c11_ios_ustun *ustun;
    c11_ios_udp *udp;
    uint16_t local_port;
    screen_stream_config cfg;
    c11_ios_rtp *rtp;

    pthread_t thread;
    int started;
    int stop;
    int alive;
    int want_key;
    char err[256];
    char reason[160];

    c11_ios_screen_au_fn on_au;
    void *ctx;

    uint64_t packets;
    uint64_t aus;
    uint64_t keyframes;
    uint64_t rtcp_sent;
    uint64_t pli_sent;
    int64_t last_key_ms;
};

/* parse_stream_config reads CoreDevice.output.connection.streamConfig. */
int screen_parse_stream_config(const xpc_message *reply, screen_stream_config *out, char *err,
                               size_t errlen);

/* Byte-level helpers, exposed for tests. */
int screen_build_pli(uint8_t out[12], uint32_t host_ssrc, uint32_t device_ssrc);
size_t screen_build_rr(uint8_t *out, size_t cap, uint32_t host_ssrc, uint32_t device_ssrc,
                       const char *cname);

#endif /* C11_IOS_SCREEN_H */
