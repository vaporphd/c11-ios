/*
 * c11-ios — src/ustun.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * CoreDeviceProxy packet tunnel with UDP endpoints.
 *
 * The protocol is small: a fixed preamble ("CDTunnel\0" + one length byte +
 * JSON with the tunnel addresses), then bare IPv6 packets in both directions
 * with no length prefix — the IPv6 payload length is the frame size. That is
 * why a whole TCP/IP stack is not needed: only UDP ports are demultiplexed.
 */

#include "c11_ios.h"
#include "ustun.h"

#include "internal.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ipv6.h"
#include "json.h"

#define USTUN_PROXY_SERVICE "com.apple.internal.devicecompute.CoreDeviceProxy"
#define USTUN_MAGIC "CDTunnel\0" /* nine bytes, NUL included */
#define USTUN_MAGIC_LEN 9
#define USTUN_HANDSHAKE_MTU 1280
#define USTUN_MAX_DATAGRAM 2048
#define USTUN_QUEUE_LEN 64

typedef struct {
    uint8_t data[USTUN_MAX_DATAGRAM];
    size_t len;
    uint16_t src_port;
    uint8_t src[16];
} udp_datagram;

struct c11_ios_udp {
    c11_ios_ustun *tun;
    uint16_t port;
    udp_datagram queue[USTUN_QUEUE_LEN];
    int head;
    int count;
    uint64_t drops;
    pthread_mutex_t mu;
    pthread_cond_t cond;
    int closed;
    struct c11_ios_udp *next;
};

struct c11_ios_ustun {
    c11_ios *ios;
    c11_ios_service_stream *stream;
    uint8_t client[16];
    uint8_t server[16];
    char client_text[C11_IOS_ADDR_MAX];
    char server_text[C11_IOS_ADDR_MAX];
    int mtu;

    pthread_t reader;
    int reader_started;
    pthread_mutex_t mu; /* sockets list and stop flag */
    pthread_mutex_t write_mu;
    c11_ios_udp *sockets;
    int stop;
    int failed;
    char err[256];
};

static void set_err(char *err, size_t errlen, const char *message) {
    if (err != NULL && errlen > 0) {
        snprintf(err, errlen, "%s", message);
    }
}

/* The device answers with camelCase keys; older captures and the Go side use
 * PascalCase. Accept both so a firmware change does not break the tunnel. */
static const json_value *get_key(const json_value *object, const char *lower, const char *upper) {
    const json_value *value = json_get(object, lower);
    return value != NULL ? value : json_get(object, upper);
}

int ustun_parse_handshake(const char *json, size_t len, ustun_handshake_reply *out, char *err,
                          size_t errlen) {
    if (json == NULL || out == NULL) {
        set_err(err, errlen, "ustun: null handshake");
        return -1;
    }
    char parse_err[128] = {0};
    json_value *root = json_parse(json, len, parse_err, sizeof(parse_err));
    if (root == NULL) {
        char message[192];
        snprintf(message, sizeof(message), "ustun: bad handshake json: %s", parse_err);
        set_err(err, errlen, message);
        return -1;
    }
    memset(out, 0, sizeof(*out));
    const char *server = json_string(get_key(root, "serverAddress", "ServerAddress"));
    const json_value *client_params = get_key(root, "clientParameters", "ClientParameters");
    const char *client = client_params != NULL
                             ? json_string(get_key(client_params, "address", "Address"))
                             : NULL;
    if (server == NULL || client == NULL) {
        json_free(root);
        set_err(err, errlen, "ustun: handshake lacks tunnel addresses");
        return -1;
    }
    snprintf(out->server, sizeof(out->server), "%s", server);
    snprintf(out->client, sizeof(out->client), "%s", client);
    out->mtu = USTUN_HANDSHAKE_MTU;
    int mtu = 0;
    if (client_params != NULL &&
        json_int(get_key(client_params, "mtu", "Mtu"), &mtu) == 0 && mtu > 0) {
        out->mtu = mtu;
    }
    json_free(root);
    return 0;
}

static int stream_write(c11_ios_ustun *tun, const void *buf, size_t len) {
    return c11_ios_service_stream_write(tun->ios, tun->stream, buf, len) == C11_IOS_OK ? 0 : -1;
}

static int stream_read(c11_ios_ustun *tun, void *buf, size_t len) {
    return c11_ios_service_stream_read(tun->ios, tun->stream, buf, len) == C11_IOS_OK ? 0 : -1;
}

static int handshake(c11_ios_ustun *tun, char *err, size_t errlen) {
    char body[96];
    int body_len = snprintf(body, sizeof(body),
                            "{\"type\":\"clientHandshakeRequest\",\"mtu\":%d}",
                            USTUN_HANDSHAKE_MTU);
    if (body_len <= 0 || body_len >= (int)sizeof(body) || body_len > 255) {
        set_err(err, errlen, "ustun: handshake body");
        return -1;
    }
    uint8_t head[USTUN_MAGIC_LEN + 1];
    memcpy(head, USTUN_MAGIC, USTUN_MAGIC_LEN);
    head[USTUN_MAGIC_LEN] = (uint8_t)body_len;
    if (stream_write(tun, head, sizeof(head)) != 0 || stream_write(tun, body, (size_t)body_len) != 0) {
        set_err(err, errlen, "ustun: handshake write failed");
        return -1;
    }

    /* The reply header is the magic plus one byte; the last byte is the size. */
    uint8_t reply_head[USTUN_MAGIC_LEN + 1];
    if (stream_read(tun, reply_head, sizeof(reply_head)) != 0) {
        set_err(err, errlen, "ustun: handshake read failed");
        return -1;
    }
    size_t size = reply_head[sizeof(reply_head) - 1];
    if (size == 0 || size > 250) {
        set_err(err, errlen, "ustun: handshake reply size");
        return -1;
    }
    char raw[251];
    if (getenv("USTUN_DEBUG") != NULL) {
        fprintf(stderr, "ustun: handshake header %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x (size=%zu)\n",
                reply_head[0], reply_head[1], reply_head[2], reply_head[3], reply_head[4],
                reply_head[5], reply_head[6], reply_head[7], reply_head[8], reply_head[9], size);
    }
    if (stream_read(tun, raw, size) != 0) {
        set_err(err, errlen, "ustun: handshake reply read failed");
        return -1;
    }
    if (getenv("USTUN_DEBUG") != NULL) {
        fprintf(stderr, "ustun: handshake body %.*s\n", (int)size, raw);
    }
    ustun_handshake_reply reply;
    if (ustun_parse_handshake(raw, size, &reply, err, errlen) != 0) {
        return -1;
    }
    if (ipv6_parse_text(reply.client, tun->client) != 0 ||
        ipv6_parse_text(reply.server, tun->server) != 0) {
        char message[192];
        snprintf(message, sizeof(message), "ustun: bad tunnel addresses (%s / %s)", reply.client,
                 reply.server);
        set_err(err, errlen, message);
        return -1;
    }
    snprintf(tun->client_text, sizeof(tun->client_text), "%s", reply.client);
    snprintf(tun->server_text, sizeof(tun->server_text), "%s", reply.server);
    tun->mtu = reply.mtu;
    return 0;
}

static c11_ios_udp *socket_for_port(c11_ios_ustun *tun, uint16_t port) {
    pthread_mutex_lock(&tun->mu);
    c11_ios_udp *sock = tun->sockets;
    while (sock != NULL && sock->port != port) {
        sock = sock->next;
    }
    pthread_mutex_unlock(&tun->mu);
    return sock;
}

static void deliver(c11_ios_udp *sock, const ipv6_udp_view *view) {
    pthread_mutex_lock(&sock->mu);
    if (sock->closed) {
        pthread_mutex_unlock(&sock->mu);
        return;
    }
    if (sock->count == USTUN_QUEUE_LEN) {
        /* Keep the freshest frames: drop the oldest, not the newest. */
        sock->head = (sock->head + 1) % USTUN_QUEUE_LEN;
        sock->count--;
        sock->drops++;
    }
    int index = (sock->head + sock->count) % USTUN_QUEUE_LEN;
    udp_datagram *slot = &sock->queue[index];
    size_t len = view->payload_len;
    if (len > sizeof(slot->data)) {
        len = sizeof(slot->data);
    }
    memcpy(slot->data, view->payload, len);
    slot->len = len;
    slot->src_port = view->src_port;
    memcpy(slot->src, view->src, 16);
    sock->count++;
    pthread_cond_signal(&sock->cond);
    pthread_mutex_unlock(&sock->mu);
}

static void *reader_main(void *arg) {
    c11_ios_ustun *tun = arg;
    size_t cap = IPV6_HEADER_LEN + (size_t)tun->mtu;
    uint8_t *packet = malloc(cap);
    if (packet == NULL) {
        pthread_mutex_lock(&tun->mu);
        tun->failed = 1;
        snprintf(tun->err, sizeof(tun->err), "ustun: out of memory");
        pthread_mutex_unlock(&tun->mu);
        return NULL;
    }
    for (;;) {
        pthread_mutex_lock(&tun->mu);
        int stop = tun->stop;
        pthread_mutex_unlock(&tun->mu);
        if (stop) {
            break;
        }
        if (stream_read(tun, packet, IPV6_HEADER_LEN) != 0) {
            goto failed;
        }
        if ((packet[0] >> 4) != 6) {
            pthread_mutex_lock(&tun->mu);
            snprintf(tun->err, sizeof(tun->err), "ustun: not ipv6 (version %d)", packet[0] >> 4);
            pthread_mutex_unlock(&tun->mu);
            goto failed;
        }
        size_t payload_len = ((size_t)packet[4] << 8) | packet[5];
        if (IPV6_HEADER_LEN + payload_len > cap) {
            pthread_mutex_lock(&tun->mu);
            snprintf(tun->err, sizeof(tun->err), "ustun: packet %zu exceeds mtu %d", payload_len,
                     tun->mtu);
            pthread_mutex_unlock(&tun->mu);
            goto failed;
        }
        if (payload_len > 0 && stream_read(tun, packet + IPV6_HEADER_LEN, payload_len) != 0) {
            goto failed;
        }
        ipv6_udp_view view;
        if (ipv6_parse_udp(packet, IPV6_HEADER_LEN + payload_len, &view) != 0) {
            continue; /* not UDP or malformed: the media path has no use for it */
        }
        c11_ios_udp *sock = socket_for_port(tun, view.dst_port);
        if (sock != NULL) {
            deliver(sock, &view);
        }
    }
    free(packet);
    return NULL;

failed:
    pthread_mutex_lock(&tun->mu);
    if (!tun->stop) {
        tun->failed = 1;
        if (tun->err[0] == '\0') {
            const char *why = c11_ios_last_error(tun->ios);
            if (why != NULL && why[0] != '\0') {
                snprintf(tun->err, sizeof(tun->err), "ustun: tunnel stream failed: %s", why);
            } else {
                snprintf(tun->err, sizeof(tun->err), "ustun: tunnel stream failed");
            }
        }
    }
    pthread_mutex_unlock(&tun->mu);
    free(packet);
    return NULL;
}

int ustun_open(c11_ios *ios, const char *udid, c11_ios_ustun **out, char *err, size_t errlen) {
    if (ios == NULL || udid == NULL || out == NULL) {
        set_err(err, errlen, "ustun: bad arguments");
        return -1;
    }
    *out = NULL;
    c11_ios_ustun *tun = calloc(1, sizeof(*tun));
    if (tun == NULL) {
        set_err(err, errlen, "ustun: out of memory");
        return -1;
    }
    tun->ios = ios;
    pthread_mutex_init(&tun->mu, NULL);
    pthread_mutex_init(&tun->write_mu, NULL);
    if (c11_ios_service_stream_open(ios, udid, USTUN_PROXY_SERVICE, &tun->stream) != C11_IOS_OK) {
        char message[256];
        snprintf(message, sizeof(message), "ustun: proxy service: %s",
                 c11_ios_last_error(ios));
        set_err(err, errlen, message);
        ustun_close(tun);
        return -1;
    }
    if (handshake(tun, err, errlen) != 0) {
        ustun_close(tun);
        return -1;
    }
    if (pthread_create(&tun->reader, NULL, reader_main, tun) != 0) {
        set_err(err, errlen, "ustun: reader thread");
        ustun_close(tun);
        return -1;
    }
    tun->reader_started = 1;
    *out = tun;
    return 0;
}

const char *ustun_client_addr(c11_ios_ustun *tun) { return tun != NULL ? tun->client_text : NULL; }

const char *ustun_server_addr(c11_ios_ustun *tun) { return tun != NULL ? tun->server_text : NULL; }

int ustun_failed(c11_ios_ustun *tun, char *err, size_t errlen) {
    if (tun == NULL) {
        if (err != NULL && errlen > 0) {
            snprintf(err, errlen, "ustun: no tunnel");
        }
        return 1;
    }
    pthread_mutex_lock(&tun->mu);
    int failed = tun->failed;
    if (failed && err != NULL && errlen > 0) {
        snprintf(err, errlen, "%s", tun->err[0] != '\0' ? tun->err : "ustun: reader stopped");
    }
    pthread_mutex_unlock(&tun->mu);
    return failed;
}

int ustun_udp_open(c11_ios_ustun *tun, uint16_t port, c11_ios_udp **out, char *err,
                   size_t errlen) {
    if (tun == NULL || out == NULL) {
        set_err(err, errlen, "ustun: bad arguments");
        return -1;
    }
    *out = NULL;
    pthread_mutex_lock(&tun->mu);
    if (tun->stop || tun->failed) {
        pthread_mutex_unlock(&tun->mu);
        char message[256];
        snprintf(message, sizeof(message), "ustun: tunnel unavailable: %s",
                 tun->err[0] != '\0' ? tun->err : "closed");
        set_err(err, errlen, message);
        return -1;
    }
    if (port == 0) {
        /* Pick a free local port. The device only ever talks to the port it
         * was told, so any unused high port works. */
        uint16_t candidate = (uint16_t)(40000 + (rand() % 20000));
        int taken = 1;
        for (int tries = 0; tries < 64 && taken; tries++) {
            taken = 0;
            for (c11_ios_udp *s = tun->sockets; s != NULL; s = s->next) {
                if (s->port == candidate) {
                    taken = 1;
                    candidate = (uint16_t)(candidate + 1 + (rand() % 97));
                    break;
                }
            }
        }
        if (taken) {
            pthread_mutex_unlock(&tun->mu);
            set_err(err, errlen, "ustun: no free udp port");
            return -1;
        }
        port = candidate;
    }
    c11_ios_udp *sock = calloc(1, sizeof(*sock));
    if (sock == NULL) {
        pthread_mutex_unlock(&tun->mu);
        set_err(err, errlen, "ustun: out of memory");
        return -1;
    }
    sock->tun = tun;
    sock->port = port;
    pthread_mutex_init(&sock->mu, NULL);
    pthread_cond_init(&sock->cond, NULL);
    sock->next = tun->sockets;
    tun->sockets = sock;
    pthread_mutex_unlock(&tun->mu);
    *out = sock;
    return 0;
}

uint16_t ustun_udp_port(c11_ios_udp *sock) { return sock != NULL ? sock->port : 0; }

int ustun_udp_recv(c11_ios_udp *sock, uint8_t *buf, size_t cap, size_t *got, char *src,
                   size_t srclen, uint16_t *src_port, int timeout_ms) {
    if (sock == NULL || buf == NULL || got == NULL) {
        return -1;
    }
    struct timespec deadline;
    if (timeout_ms >= 0) {
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += timeout_ms / 1000;
        deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec += 1;
            deadline.tv_nsec -= 1000000000L;
        }
    }
    pthread_mutex_lock(&sock->mu);
    while (sock->count == 0 && !sock->closed) {
        if (timeout_ms < 0) {
            pthread_cond_wait(&sock->cond, &sock->mu);
        } else {
            int rc = pthread_cond_timedwait(&sock->cond, &sock->mu, &deadline);
            if (rc == ETIMEDOUT && sock->count == 0) {
                pthread_mutex_unlock(&sock->mu);
                return 1;
            }
        }
    }
    if (sock->count == 0) {
        pthread_mutex_unlock(&sock->mu);
        return -1; /* closed */
    }
    udp_datagram *slot = &sock->queue[sock->head];
    size_t len = slot->len < cap ? slot->len : cap;
    memcpy(buf, slot->data, len);
    *got = len;
    if (src != NULL && srclen > 0) {
        ipv6_text(slot->src, src);
    }
    if (src_port != NULL) {
        *src_port = slot->src_port;
    }
    sock->head = (sock->head + 1) % USTUN_QUEUE_LEN;
    sock->count--;
    pthread_mutex_unlock(&sock->mu);
    return 0;
}

int ustun_udp_send(c11_ios_udp *sock, const uint8_t *buf, size_t len, const char *dst,
                   uint16_t dst_port) {
    if (sock == NULL || sock->tun == NULL || dst == NULL) {
        return -1;
    }
    c11_ios_ustun *tun = sock->tun;
    uint8_t dst_addr[16];
    if (ipv6_parse_text(dst, dst_addr) != 0) {
        return -1;
    }
    size_t cap = IPV6_HEADER_LEN + UDP_HEADER_LEN + len;
    uint8_t *packet = malloc(cap);
    if (packet == NULL) {
        return -1;
    }
    size_t total = ipv6_build_udp(packet, cap, tun->client, dst_addr, sock->port, dst_port, buf,
                                  len);
    if (total == 0) {
        free(packet);
        return -1;
    }
    pthread_mutex_lock(&tun->write_mu);
    int rc = stream_write(tun, packet, total);
    pthread_mutex_unlock(&tun->write_mu);
    free(packet);
    return rc;
}

uint64_t ustun_udp_drops(c11_ios_udp *sock) {
    if (sock == NULL) {
        return 0;
    }
    pthread_mutex_lock(&sock->mu);
    uint64_t drops = sock->drops;
    pthread_mutex_unlock(&sock->mu);
    return drops;
}

void ustun_udp_close(c11_ios_udp *sock) {
    if (sock == NULL) {
        return;
    }
    c11_ios_ustun *tun = sock->tun;
    pthread_mutex_lock(&sock->mu);
    sock->closed = 1;
    pthread_cond_broadcast(&sock->cond);
    pthread_mutex_unlock(&sock->mu);
    if (tun != NULL) {
        pthread_mutex_lock(&tun->mu);
        c11_ios_udp **link = &tun->sockets;
        while (*link != NULL && *link != sock) {
            link = &(*link)->next;
        }
        if (*link == sock) {
            *link = sock->next;
        }
        pthread_mutex_unlock(&tun->mu);
    }
    pthread_mutex_destroy(&sock->mu);
    pthread_cond_destroy(&sock->cond);
    free(sock);
}

void ustun_close(c11_ios_ustun *tun) {
    if (tun == NULL) {
        return;
    }
    pthread_mutex_lock(&tun->mu);
    tun->stop = 1;
    c11_ios_udp *sock = tun->sockets;
    tun->sockets = NULL;
    pthread_mutex_unlock(&tun->mu);
    /* Wake the reader before touching the stream, then let it leave. */
    if (tun->stream != NULL) {
        c11_ios_service_stream_shutdown(tun->ios, tun->stream);
    }
    if (tun->reader_started) {
        pthread_join(tun->reader, NULL);
        tun->reader_started = 0;
    }
    while (sock != NULL) {
        c11_ios_udp *next = sock->next;
        sock->tun = NULL;
        ustun_udp_close(sock);
        sock = next;
    }
    if (tun->stream != NULL) {
        c11_ios_service_stream_close(tun->stream);
        tun->stream = NULL;
    }
    pthread_mutex_destroy(&tun->mu);
    pthread_mutex_destroy(&tun->write_mu);
    free(tun);
}

/* Public ABI. The internal functions keep the implementation names; these
 * wrappers are what the tools and the device process link against. */
int c11_ios_ustun_open(c11_ios *ios, const char *udid, c11_ios_ustun **tun) {
    char err[256] = {0};
    int rc = ustun_open(ios, udid, tun, err, sizeof(err));
    if (rc != 0 && ios != NULL) {
        api_set_error(ios, err);
    }
    return rc == 0 ? C11_IOS_OK : C11_IOS_ERR_IO;
}

const char *c11_ios_ustun_client_addr(c11_ios_ustun *tun) { return ustun_client_addr(tun); }

const char *c11_ios_ustun_server_addr(c11_ios_ustun *tun) { return ustun_server_addr(tun); }

void c11_ios_ustun_close(c11_ios_ustun *tun) { ustun_close(tun); }

int c11_ios_ustun_failed(c11_ios_ustun *tun, char *err, size_t errlen) {
    return ustun_failed(tun, err, errlen);
}

int c11_ios_ustun_udp_open(c11_ios_ustun *tun, uint16_t port, c11_ios_udp **sock) {
    char err[256] = {0};
    int rc = ustun_udp_open(tun, port, sock, err, sizeof(err));
    if (rc != 0 && tun != NULL) {
        api_set_error(tun->ios, err);
    }
    return rc == 0 ? C11_IOS_OK : C11_IOS_ERR_IO;
}

uint16_t c11_ios_ustun_udp_port(c11_ios_udp *sock) { return ustun_udp_port(sock); }

int c11_ios_ustun_udp_recv(c11_ios_udp *sock, void *buf, size_t cap, size_t *got,
                           int timeout_ms) {
    return ustun_udp_recv(sock, buf, cap, got, NULL, 0, NULL, timeout_ms);
}

int c11_ios_ustun_udp_send(c11_ios_udp *sock, const void *buf, size_t len, const char *dst,
                           uint16_t dst_port) {
    return ustun_udp_send(sock, buf, len, dst, dst_port);
}

uint64_t c11_ios_ustun_udp_drops(c11_ios_udp *sock) { return ustun_udp_drops(sock); }

void c11_ios_ustun_udp_close(c11_ios_udp *sock) { ustun_udp_close(sock); }
