/*
 * c11-ios — src/screen.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Screen stream in C, replacing the Go display package. It opens the display
 * service, asks the device to send media to our UDP port on the packet tunnel,
 * depacketizes RTP into Annex-B access units, and keeps the stream alive:
 * without RTCP receiver reports the device stops sending after its timeout.
 */

#include "screen.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "coredevice.h"
#include "internal.h"
#include "xpc.h"
#include "xpc_writer.h"

#define DISPLAY_SERVICE "com.apple.coredevice.displayservice"
#define START_FEATURE "com.apple.coredevice.feature.startmediastream"
#define START_ACTION "com.apple.coredevice.action.mediastreamstart"
#define STOP_FEATURE "com.apple.coredevice.feature.stopmediastream"
#define STOP_ACTION "com.apple.coredevice.action.mediastreamstop"

#define RECV_TIMEOUT_MS 500
#define PLI_INTERVAL_MS 4000

/* The negotiator offer is a serialized AVCMediaStreamNegotiator blob captured
 * from a working session; the device echoes it back in the answer. */
static const char kOfferBase64[] =
    "YnBsaXN0MDDUAQIDBAUGBwhfECFhdmNNZWRpYVN0cmVhbU5lZ290aWF0b3JNZWRpYUJsb2JfEBxh"
    "dmNNZWRpYVN0cmVhbU5lZ290aWF0b3JNb2RlXxAaYXZjTWVkaWFTdHJlYW1PcHRpb25DYWxsSURf"
    "ECZhdmNNZWRpYVN0cmVhbU9wdGlvblJlbW90ZUVuZHBvaW50SW5mb08QvHja42AUYNQK5JiwfeVF"
    "JgEGKXuOaiEuDqCYxOF2ZgUGMJsJiY1FXIrTzSfYOjjcytBagdGCwcE+gDGB0Yg3LDM5tSi/UsFQ"
    "z1zPwIHBi5PjlbwAg0RDA6MXNweDwIGLD5WBHAUvLiCnYUunsERDghcrh4BAiwJYvuHWEU6gPBtQ"
    "jEXgiRFEbPY7JqAYB4Rz6Lo+kOMA4fSdkwFyBICqGQVWM2U0HLjbfmnBgZdvGQuYGhgZJjAyAgBv"
    "JDj2EAVfECQ5MkU2NDJCMy04OTA1LTRGMEUtQUIzMy04NzU2RjkyRTdFM0NPEB4IABABGgdNYWMx"
    "NSw5IggyMjA1LjMuMSoFMjVGODAACAARADUAVABxAJoBWQFbAYIAAAAAAAACAQAAAAAAAAAJAAAA"
    "AAAAAAAAAAAAAAABow==";

static int base64_value(char c) {
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '+' || c == '-') {
        return 62;
    }
    if (c == '/' || c == '_') {
        return 63;
    }
    return -1;
}

static size_t base64_decode(const char *in, uint8_t *out, size_t cap) {
    size_t len = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (const char *p = in; *p != '\0'; p++) {
        if (*p == '=' || *p == '\n' || *p == '\r') {
            continue;
        }
        int value = base64_value(*p);
        if (value < 0) {
            return 0;
        }
        acc = (acc << 6) | (uint32_t)value;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (len >= cap) {
                return 0;
            }
            out[len++] = (uint8_t)(acc >> bits);
        }
    }
    return len;
}

int screen_build_pli(uint8_t out[12], uint32_t host_ssrc, uint32_t device_ssrc) {
    if (out == NULL) {
        return -1;
    }
    out[0] = 0x81;
    out[1] = 206;
    out[2] = 0;
    out[3] = 2;
    out[4] = (uint8_t)(host_ssrc >> 24);
    out[5] = (uint8_t)(host_ssrc >> 16);
    out[6] = (uint8_t)(host_ssrc >> 8);
    out[7] = (uint8_t)host_ssrc;
    out[8] = (uint8_t)(device_ssrc >> 24);
    out[9] = (uint8_t)(device_ssrc >> 16);
    out[10] = (uint8_t)(device_ssrc >> 8);
    out[11] = (uint8_t)device_ssrc;
    return 0;
}

size_t screen_build_rr(uint8_t *out, size_t cap, uint32_t host_ssrc, uint32_t device_ssrc,
                       const char *cname) {
    if (out == NULL || cname == NULL) {
        return 0;
    }
    size_t cname_len = strlen(cname);
    size_t item_len = 2 + cname_len;
    while (item_len % 4 != 0) {
        item_len++;
    }
    size_t sdes_len = 4 + 4 + item_len + 4;
    size_t total = 12 + sdes_len;
    if (total > cap) {
        return 0;
    }
    uint8_t *p = out;
    *p++ = 0x81;
    *p++ = 201;
    *p++ = 0;
    *p++ = 7;
    *p++ = (uint8_t)(host_ssrc >> 24);
    *p++ = (uint8_t)(host_ssrc >> 16);
    *p++ = (uint8_t)(host_ssrc >> 8);
    *p++ = (uint8_t)host_ssrc;
    *p++ = (uint8_t)(device_ssrc >> 24);
    *p++ = (uint8_t)(device_ssrc >> 16);
    *p++ = (uint8_t)(device_ssrc >> 8);
    *p++ = (uint8_t)device_ssrc;

    *p++ = 0x81;
    *p++ = 202;
    /* The SDES length field counts 32-bit words after its own header, minus
     * one; it must match the bytes the Go path used to send. */
    size_t words = (sdes_len - 4) / 4 - 1;
    *p++ = (uint8_t)(words >> 8);
    *p++ = (uint8_t)words;
    *p++ = (uint8_t)(host_ssrc >> 24);
    *p++ = (uint8_t)(host_ssrc >> 16);
    *p++ = (uint8_t)(host_ssrc >> 8);
    *p++ = (uint8_t)host_ssrc;
    *p++ = 1; /* CNAME item */
    *p++ = (uint8_t)cname_len;
    memcpy(p, cname, cname_len);
    p += cname_len;
    while ((size_t)(p - out) % 4 != 0) {
        *p++ = 0;
    }
    memset(p, 0, 4);
    p += 4;
    return (size_t)(p - out);
}

static const xpc_value *dict_get(const xpc_value *dict, const char *key) {
    return dict != NULL ? xpc_dict_get(dict, key) : NULL;
}

static int value_u64(const xpc_value *v, uint64_t *out) {
    if (v == NULL || out == NULL) {
        return -1;
    }
    if (v->kind == XPC_UINT64) {
        *out = v->uinteger;
        return 0;
    }
    if (v->kind == XPC_INT64) {
        *out = (uint64_t)v->integer;
        return 0;
    }
    /* Some streamConfig fields (RTCPSendInterval) are doubles. */
    if (v->kind == XPC_DOUBLE && v->real >= 0) {
        *out = (uint64_t)v->real;
        return 0;
    }
    return -1;
}

static int value_bool(const xpc_value *v) {
    return v != NULL && v->kind == XPC_BOOL && v->boolean;
}

int screen_parse_stream_config(const xpc_message *reply, screen_stream_config *out, char *err,
                               size_t errlen) {
    if (reply == NULL || out == NULL) {
        snprintf(err, errlen, "screen: no reply");
        return -1;
    }
    memset(out, 0, sizeof(*out));
    const xpc_value *output = coredevice_output(reply);
    if (output == NULL) {
        const char *device_error = coredevice_error(reply);
        snprintf(err, errlen, "screen: device error: %s",
                 device_error != NULL ? device_error : "no output");
        return -1;
    }
    const xpc_value *sc = dict_get(dict_get(output, "connection"), "streamConfig");
    if (sc == NULL) {
        snprintf(err, errlen, "screen: reply has no streamConfig");
        return -1;
    }
    if (getenv("SCREEN_DEBUG") != NULL) {
        for (size_t i = 0; i < sc->pair_count; i++) {
            const xpc_value *v = sc->values[i];
            fprintf(stderr, "streamConfig[%s] kind=%d str=%s int=%lld uint=%llu\n", sc->keys[i],
                    (int)v->kind, v->string ? v->string : "-", (long long)v->integer,
                    (unsigned long long)v->uinteger);
        }
    }
    const char *source_ip = xpc_as_string(dict_get(sc, "SourceIP"));
    /* The device spells it "DestIp"; keep the older spelling as a fallback. */
    const char *dest_ip = xpc_as_string(dict_get(sc, "DestIp"));
    if (dest_ip == NULL) {
        dest_ip = xpc_as_string(dict_get(sc, "DestIP"));
    }
    uint64_t source_port = 0, dest_port = 0, value = 0;
    if (value_u64(dict_get(sc, "SourcePort"), &source_port) != 0 ||
        value_u64(dict_get(sc, "DestPort"), &dest_port) != 0 || source_ip == NULL ||
        source_port == 0 || dest_port == 0) {
        snprintf(err, errlen, "screen: incomplete streamConfig");
        return -1;
    }
    snprintf(out->source_ip, sizeof(out->source_ip), "%s", source_ip);
    if (dest_ip != NULL) {
        snprintf(out->dest_ip, sizeof(out->dest_ip), "%s", dest_ip);
    }
    out->source_port = (uint16_t)source_port;
    out->dest_port = (uint16_t)dest_port;
    if (value_u64(dict_get(sc, "RxPayloadType"), &value) == 0) {
        out->payload_type = (int)value;
    }
    if (value_u64(dict_get(sc, "LocalSSRC"), &value) == 0) {
        out->device_ssrc = (uint32_t)value;
    }
    if (value_u64(dict_get(sc, "RemoteSSRC"), &value) == 0) {
        out->host_ssrc = (uint32_t)value;
    }
    if (value_u64(dict_get(sc, "Framerate"), &value) == 0) {
        out->framerate = (int)value;
    }
    out->rtcp_enabled = value_bool(dict_get(sc, "RTCPEnabled"));
    if (value_u64(dict_get(sc, "RTCPSendInterval"), &value) == 0) {
        out->rtcp_interval_seconds = (int)value;
    }
    return 0;
}

typedef struct {
    const char *receiver_ip;
    const char *sender_ip;
    uint16_t receiver_port;
    const uint8_t *offer;
    size_t offer_len;
} start_params;

static void option_int(xpc_writer *w, const char *key, int64_t value) {
    xpcw_key(w, key);
    xpc_dict_token token;
    xpcw_dict_open(w, 1, &token);
    xpcw_key(w, "int");
    xpcw_int64(w, value);
    xpcw_dict_close(w, token);
}

static void option_string(xpc_writer *w, const char *key, const char *value) {
    xpcw_key(w, key);
    xpc_dict_token token;
    xpcw_dict_open(w, 1, &token);
    xpcw_key(w, "string");
    xpcw_string(w, value);
    xpcw_dict_close(w, token);
}

static void option_uuid(xpc_writer *w, const char *key, const uint8_t uuid[16]) {
    xpcw_key(w, key);
    xpc_dict_token token;
    xpcw_dict_open(w, 1, &token);
    xpcw_key(w, "uuid");
    xpcw_uuid(w, uuid);
    xpcw_dict_close(w, token);
}

static void start_input(xpc_writer *w, void *context) {
    start_params *p = context;
    static const uint8_t session_id[16] = {'i', 'o', 's', 'd', 'r', 'v', '-', 'd',
                                           'e', 'v', 'i', 'c', 'e', '-', '0', '1'};
    xpc_dict_token root;
    xpcw_dict_open(w, 9, &root);
    xpcw_key(w, "clientSupportedFeatures");
    xpcw_uint64(w, 140);
    xpcw_key(w, "direction");
    xpcw_string(w, "output");
    xpcw_key(w, "negotiatorOffer");
    xpcw_data(w, p->offer, p->offer_len);
    xpcw_key(w, "options");
    {
        xpc_dict_token options;
        xpcw_dict_open(w, 5, &options);
        option_int(w, "AVCMediaStreamNegotiatorAccessNetworkType", 1);
        option_int(w, "AVCMediaStreamNegotiatorTransportProtocolType", 2);
        option_string(w, "CoreDeviceVideoDisplayMode", "DisplayByID");
        option_int(w, "VideoStreamForDisplayID", 1);
        option_uuid(w, "avcMediaStreamOptionClientSessionID", session_id);
        xpcw_dict_close(w, options);
    }
    xpcw_key(w, "receiverIP");
    xpcw_string(w, p->receiver_ip);
    xpcw_key(w, "receiverPort");
    xpcw_uint64(w, p->receiver_port);
    xpcw_key(w, "senderIP");
    xpcw_string(w, p->sender_ip);
    xpcw_key(w, "timeout");
    xpcw_uint64(w, 20);
    xpcw_key(w, "type");
    xpcw_string(w, "video");
    xpcw_dict_close(w, root);
}

static void stop_input(xpc_writer *w, void *context) {
    (void)context;
    xpc_dict_token root;
    xpcw_dict_open(w, 1, &root);
    xpcw_key(w, "stopAll");
    xpcw_bool(w, 1);
    xpcw_dict_close(w, root);
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int send_rtcp(c11_ios_screen *screen, const uint8_t *packet, size_t len) {
    if (screen->udp == NULL || !screen->cfg.rtcp_enabled) {
        return -1;
    }
    if (ustun_udp_send(screen->udp, packet, len, screen->cfg.source_ip,
                       screen->cfg.source_port) != 0) {
        return -1;
    }
    screen->rtcp_sent++;
    return 0;
}

static void screen_fail(c11_ios_screen *screen, const char *reason) {
    __atomic_store_n(&screen->alive, 0, __ATOMIC_RELAXED);
    snprintf(screen->reason, sizeof(screen->reason), "%s", reason != NULL ? reason : "screen: stopped");
    fprintf(stderr, "screen: stream stopped: %s\n", screen->reason);
    fflush(stderr);
}

static void *screen_thread(void *arg) {
    c11_ios_screen *screen = arg;
    uint8_t pli[12];
    screen_build_pli(pli, screen->cfg.host_ssrc, screen->cfg.device_ssrc);
    uint8_t rr[128];
    size_t rr_len = screen_build_rr(rr, sizeof(rr), screen->cfg.host_ssrc, screen->cfg.device_ssrc,
                                    "iosdrv");
    int64_t next_rr = now_ms() + 1000;
    int64_t next_pli_check = now_ms() + PLI_INTERVAL_MS;
    uint8_t buf[2048];

    while (!screen->stop) {
        char tun_err[160] = {0};
        if (c11_ios_ustun_failed(screen->ustun, tun_err, sizeof(tun_err))) {
            /* The reader thread died. Waiting on the UDP queue would time out
             * forever and /health would keep reporting a frozen stream; stop
             * with the reason so the device process can reopen the session. */
            screen_fail(screen, tun_err);
            break;
        }
        size_t got = 0;
        int rc = ustun_udp_recv(screen->udp, buf, sizeof(buf), &got, NULL, 0, NULL,
                                RECV_TIMEOUT_MS);
        if (rc == 0) {
            screen->packets++;
            c11_ios_rtp_au au;
            if (c11_ios_rtp_push(screen->rtp, buf, got, &au) == 1) {
                screen->aus++;
                if (au.keyframe) {
                    screen->keyframes++;
                    screen->last_key_ms = now_ms();
                }
                if (screen->on_au != NULL) {
                    screen->on_au(screen->ctx, &au);
                }
            }
        } else if (rc < 0) {
            screen_fail(screen, "screen: udp queue closed");
            break;
        }
        int64_t now = now_ms();
        if (now >= next_rr && rr_len > 0) {
            send_rtcp(screen, rr, rr_len);
            next_rr = now + (int64_t)(screen->cfg.rtcp_interval_seconds > 0
                                          ? screen->cfg.rtcp_interval_seconds
                                          : 1) *
                                 1000;
        }
        if (__atomic_exchange_n(&screen->want_key, 0, __ATOMIC_RELAXED)) {
            if (send_rtcp(screen, pli, sizeof(pli)) == 0) {
                screen->pli_sent++;
            }
        }
        if (now >= next_pli_check) {
            /* The device never sends periodic IDRs; a viewer that joined late
             * needs one, and without a keyframe the stream is a black screen. */
            if (screen->last_key_ms == 0 || now - screen->last_key_ms > PLI_INTERVAL_MS) {
                if (send_rtcp(screen, pli, sizeof(pli)) == 0) {
                    screen->pli_sent++;
                }
            }
            next_pli_check = now + PLI_INTERVAL_MS;
        }
    }
    return NULL;
}

static void screen_free(c11_ios_screen *screen) {
    if (screen == NULL) {
        return;
    }
    if (screen->udp != NULL) {
        c11_ios_ustun_udp_close(screen->udp);
    }
    if (screen->rtp != NULL) {
        c11_ios_rtp_free(screen->rtp);
    }
    if (screen->ustun != NULL) {
        c11_ios_ustun_close(screen->ustun);
    }
    if (screen->service_fd >= 0) {
        close(screen->service_fd);
    }
    tunnel_close(&screen->tunnel);
    free(screen);
}

c11_ios_screen *c11_ios_screen_open(c11_ios *ios, const char *udid, int64_t width, int64_t height,
                                    c11_ios_screen_au_fn on_au, void *ctx) {
    (void)width;
    (void)height;
    if (ios == NULL || udid == NULL) {
        api_set_error(ios, "screen: bad arguments");
        return NULL;
    }
    c11_ios_screen *screen = calloc(1, sizeof(*screen));
    if (screen == NULL) {
        api_set_error(ios, "screen: out of memory");
        return NULL;
    }
    screen->ios = ios;
    screen->service_fd = -1;
    screen->on_au = on_au;
    screen->ctx = ctx;
    char err[256] = {0};

    /* The packet tunnel opens first: the display service connection expects
     * the proxy session to exist, and the Go path did the same. */
    if (getenv("SCREEN_DEBUG") != NULL) {
        fprintf(stderr, "screen: opening tunnel\n");
    }
    if (ustun_open(ios, udid, &screen->ustun, err, sizeof(err)) != 0) {
        api_set_error(ios, err);
        screen_free(screen);
        return NULL;
    }
    if (getenv("SCREEN_DEBUG") != NULL) {
        fprintf(stderr, "screen: opening rsd tunnel\n");
    }
    if (tunnel_open(udid, &screen->tunnel, err, sizeof(err)) != 0) {
        api_set_error(ios, err);
        screen_free(screen);
        return NULL;
    }
    if (getenv("SCREEN_DEBUG") != NULL) {
        fprintf(stderr, "screen: connecting display service\n");
    }
    if (tunnel_service_connect(&screen->tunnel, DISPLAY_SERVICE, &screen->service_fd, err,
                               sizeof(err)) != 0) {
        api_set_error(ios, err);
        screen_free(screen);
        return NULL;
    }
    if (getenv("SCREEN_DEBUG") != NULL) {
        fprintf(stderr, "screen: display service connected fd=%d\n", screen->service_fd);
    }
    if (ustun_udp_open(screen->ustun, 0, &screen->udp, err, sizeof(err)) != 0) {
        api_set_error(ios, err);
        screen_free(screen);
        return NULL;
    }
    screen->local_port = ustun_udp_port(screen->udp);

    uint8_t offer[1024];
    size_t offer_len = base64_decode(kOfferBase64, offer, sizeof(offer));
    if (offer_len == 0) {
        api_set_error(ios, "screen: offer template");
        screen_free(screen);
        return NULL;
    }
    start_params params = {
        .receiver_ip = ustun_client_addr(screen->ustun),
        .sender_ip = ustun_server_addr(screen->ustun),
        .receiver_port = screen->local_port,
        .offer = offer,
        .offer_len = offer_len,
    };
    if (getenv("SCREEN_DEBUG") != NULL) {
        fprintf(stderr, "screen: udp port=%u receiver=%s sender=%s\n", screen->local_port,
                params.receiver_ip, params.sender_ip);
    }
    xpc_message reply = {0};
    if (coredevice_invoke_ctx(screen->service_fd, START_FEATURE, START_ACTION, start_input,
                              &params, &reply, err, sizeof(err)) != 0) {
        api_set_error(ios, err);
        screen_free(screen);
        return NULL;
    }
    if (getenv("SCREEN_DEBUG") != NULL) {
        fprintf(stderr, "screen: start reply received\n");
    }
    int rc = screen_parse_stream_config(&reply, &screen->cfg, err, sizeof(err));
    if (getenv("SCREEN_DEBUG") != NULL) {
        fprintf(stderr, "screen: parse rc=%d err='%s'\n", rc, err);
    }
    xpc_free_message(&reply);
    if (rc != 0) {
        api_set_error(ios, err);
        screen_free(screen);
        return NULL;
    }
    screen->rtp = c11_ios_rtp_new();
    if (screen->rtp == NULL) {
        api_set_error(ios, "screen: out of memory");
        screen_free(screen);
        return NULL;
    }
    __atomic_store_n(&screen->alive, 1, __ATOMIC_RELAXED);
    if (pthread_create(&screen->thread, NULL, screen_thread, screen) != 0) {
        api_set_error(ios, "screen: thread");
        screen_free(screen);
        return NULL;
    }
    screen->started = 1;
    return screen;
}

int c11_ios_screen_request_keyframe(c11_ios_screen *screen) {
    if (screen == NULL) {
        return C11_IOS_ERR_INVALID;
    }
    /* No I/O here: the caller may hold the device's screen mutex, and a write
     * to a wedged tunnel would block /health and the restart watchdog with it.
     * The reader thread sends the PLI on its next tick. */
    __atomic_store_n(&screen->want_key, 1, __ATOMIC_RELAXED);
    return C11_IOS_OK;
}

void c11_ios_screen_stats(c11_ios_screen *screen, c11_ios_screen_stats_t *out) {
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (screen == NULL) {
        return;
    }
    out->packets = screen->packets;
    out->aus = screen->aus;
    out->keyframes = screen->keyframes;
    out->rtcp_sent = screen->rtcp_sent;
    out->pli_sent = screen->pli_sent;
    out->drops = screen->udp != NULL ? ustun_udp_drops(screen->udp) : 0;
    out->width = 0;
    out->height = 0;
    out->framerate = screen->cfg.framerate;
    out->payload_type = screen->cfg.payload_type;
    out->alive = __atomic_load_n(&screen->alive, __ATOMIC_RELAXED);
    snprintf(out->error, sizeof(out->error), "%s", screen->reason);
}

int c11_ios_screen_config(c11_ios_screen *screen, char *source_ip, size_t source_ip_len,
                          uint16_t *source_port) {
    if (screen == NULL) {
        return -1;
    }
    if (source_ip != NULL && source_ip_len > 0) {
        snprintf(source_ip, source_ip_len, "%s", screen->cfg.source_ip);
    }
    if (source_port != NULL) {
        *source_port = screen->cfg.source_port;
    }
    return 0;
}

void c11_ios_screen_close(c11_ios_screen *screen) {
    if (screen == NULL) {
        return;
    }
    if (screen->started) {
        screen->stop = 1;
        pthread_join(screen->thread, NULL);
        screen->started = 0;
    }
    if (screen->service_fd >= 0) {
        xpc_message reply = {0};
        char err[128] = {0};
        (void)coredevice_invoke_ctx(screen->service_fd, STOP_FEATURE, STOP_ACTION, stop_input, NULL,
                                    &reply, err, sizeof(err));
        xpc_free_message(&reply);
    }
    screen_free(screen);
}
