/*
 * c11-ios — src/rsd.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include <CommonCrypto/CommonDigest.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "h2.h"
#include "rsd.h"
#include "xpc.h"
#include "xpc_writer.h"

#define RSD_READ_TIMEOUT_SEC 5
#define RSD_MAX_MESSAGE (4 * 1024 * 1024)

static void copy_name(char *dst, size_t dstlen, const char *src) {
    if (src == NULL) {
        dst[0] = 0;
        return;
    }
    size_t n = strlen(src);
    if (n >= dstlen) {
        n = dstlen - 1;
    }
    memcpy(dst, src, n);
    dst[n] = 0;
}

static int fill_handshake(const xpc_message *msg, rsd_handshake *out, char *err, size_t errlen) {
    const xpc_value *type = xpc_dict_get(msg->body, "MessageType");
    if (type == NULL || xpc_as_string(type) == NULL ||
        strcmp(xpc_as_string(type), "Handshake") != 0) {
        snprintf(err, errlen, "rsd: first message is not a Handshake");
        return -1;
    }
    const xpc_value *props = xpc_dict_get(msg->body, "Properties");
    const xpc_value *udid = xpc_dict_get(props, "UniqueDeviceID");
    if (udid == NULL || xpc_as_string(udid) == NULL) {
        snprintf(err, errlen, "rsd: handshake has no UniqueDeviceID");
        return -1;
    }
    copy_name(out->udid, sizeof(out->udid), xpc_as_string(udid));

    const xpc_value *services = xpc_dict_get(msg->body, "Services");
    if (services != NULL && services->kind == XPC_DICT) {
        for (size_t i = 0; i < services->pair_count && out->service_count < RSD_MAX_SERVICES; i++) {
            const xpc_value *entry = services->values[i];
            const xpc_value *port = xpc_dict_get(entry, "Port");
            uint32_t value = 0;
            if (port != NULL) {
                const char *text = xpc_as_string(port);
                uint64_t number = 0;
                if (text != NULL) {
                    value = (uint32_t)strtoul(text, NULL, 10);
                } else if (xpc_as_uint64(port, &number)) {
                    value = (uint32_t)number;
                }
            }
            if (value == 0) {
                continue;
            }
            rsd_service *svc = &out->services[out->service_count++];
            copy_name(svc->name, sizeof(svc->name), services->keys[i]);
            svc->port = value;
        }
    }
    return 0;
}

/* uuid3(NAMESPACE_DNS, name): MD5 of the DNS namespace bytes and the name. */
int rsd_default_uuid(uint8_t out[16]) {
    static const uint8_t dns_ns[16] = {0x6b, 0xa7, 0xb8, 0x10, 0x9d, 0xad, 0x11, 0xd1,
                                       0x80, 0xb4, 0x00, 0xc0, 0x4f, 0xd4, 0x30, 0xc8};
    char host[256];
    if (gethostname(host, sizeof(host)) != 0) {
        return -1;
    }
    host[sizeof(host) - 1] = 0;
    CC_MD5_CTX ctx;
    unsigned char digest[CC_MD5_DIGEST_LENGTH];
    CC_MD5_Init(&ctx);
    CC_MD5_Update(&ctx, dns_ns, sizeof(dns_ns));
    CC_MD5_Update(&ctx, host, (CC_LONG)strlen(host));
    CC_MD5_Final(digest, &ctx);
    memcpy(out, digest, 16);
    out[6] = (uint8_t)((out[6] & 0x0f) | 0x30);
    out[8] = (uint8_t)((out[8] & 0x3f) | 0x80);
    return 0;
}

/* rsd_remoted_uuid asks the host remoted for the UUID it presents. Connections
 * on remoted's own tunnel are seen as the same peer, and a different UUID
 * makes iOS re-attach and reset the services, so that tunnel must reuse it. */
int rsd_remoted_uuid(uint8_t out[16]) {
    FILE *f = popen("/usr/libexec/remotectl dumpstate 2>/dev/null", "r");
    if (f == NULL) {
        return -1;
    }
    char line[512];
    int in_local = 0, found = 0;
    unsigned b[16];
    while (fgets(line, sizeof(line), f) != NULL) {
        if (strncmp(line, "Local device", 12) == 0) {
            in_local = 1;
            continue;
        }
        if (in_local && strstr(line, "UUID:") != NULL) {
            if (sscanf(strstr(line, "UUID:") + 5,
                       "%2x%2x%2x%2x-%2x%2x-%2x%2x-%2x%2x-%2x%2x%2x%2x%2x%2x", &b[0], &b[1],
                       &b[2], &b[3], &b[4], &b[5], &b[6], &b[7], &b[8], &b[9], &b[10],
                       &b[11], &b[12], &b[13], &b[14], &b[15]) == 16) {
                for (int i = 0; i < 16; i++) {
                    out[i] = (uint8_t)b[i];
                }
                found = 1;
            }
            break;
        }
    }
    pclose(f);
    return found ? 0 : -1;
}

static int send_settings(int fd) {
    uint8_t payload[12];
    /* SETTINGS_MAX_CONCURRENT_STREAMS = 100, SETTINGS_INITIAL_WINDOW_SIZE = 16 MiB. */
    payload[0] = 0;
    payload[1] = 0x03;
    payload[2] = 0;
    payload[3] = 0;
    payload[4] = 100;
    payload[5] = 0;
    payload[6] = 0x04;
    payload[7] = 0;
    payload[8] = 0;
    payload[9] = 0x01;
    payload[10] = 0;
    payload[11] = 0;
    return h2_write_frame(fd, H2_TYPE_SETTINGS, 0, 0, payload, sizeof(payload));
}

static int send_window_update(int fd) {
    uint32_t increment = 16u * 1024u * 1024u - 65535u;
    uint8_t payload[4] = {(uint8_t)(increment >> 24), (uint8_t)(increment >> 16),
                          (uint8_t)(increment >> 8), (uint8_t)increment};
    return h2_write_frame(fd, H2_TYPE_WINDOW_UPDATE, 0, 0, payload, sizeof(payload));
}

#define RSD_ROOT_STREAM 1
#define RSD_REPLY_STREAM 3

static int send_init_sequence(int fd) {
    uint8_t buf[1024];
    size_t n;

    if (send_settings(fd) != 0 || send_window_update(fd) != 0) {
        return -1;
    }
    /* The daemon validates frame ordering: headers on stream 1, then the empty
     * request, then headers on stream 3, then the term and init frames. */
    if (h2_write_frame(fd, H2_TYPE_HEADERS, 0x4, RSD_ROOT_STREAM, NULL, 0) != 0) {
        return -1;
    }
    n = xpc_encode_empty_request(buf, sizeof(buf));
    if (n == 0 || h2_write_frame(fd, H2_TYPE_DATA, 0, RSD_ROOT_STREAM, buf, (uint32_t)n) != 0) {
        return -1;
    }
    if (h2_write_frame(fd, H2_TYPE_HEADERS, 0x4, RSD_REPLY_STREAM, NULL, 0) != 0) {
        return -1;
    }
    n = xpc_encode_empty_wrapper(buf, sizeof(buf), 0x201, 0);
    if (n == 0 || h2_write_frame(fd, H2_TYPE_DATA, 0, RSD_ROOT_STREAM, buf, (uint32_t)n) != 0) {
        return -1;
    }
    n = xpc_encode_empty_wrapper(buf, sizeof(buf),
                                 XPC_FLAG_ALWAYS_SET | XPC_FLAG_INIT_HANDSHAKE, 0);
    if (n == 0 || h2_write_frame(fd, H2_TYPE_DATA, 0, RSD_REPLY_STREAM, buf, (uint32_t)n) != 0) {
        return -1;
    }
    return 0;
}

int rsd_handshake_from_fd_uuid(int fd, const uint8_t uuid[16], rsd_handshake *out, char *err,
                               size_t errlen) {
    memset(out, 0, sizeof(*out));
    struct timeval tv = {.tv_sec = RSD_READ_TIMEOUT_SEC, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (h2_send_preface(fd) != 0) {
        snprintf(err, errlen, "rsd: send preface: %s", strerror(errno));
        return -1;
    }
    if (send_init_sequence(fd) != 0) {
        snprintf(err, errlen, "rsd: send init: %s", strerror(errno));
        return -1;
    }

    uint8_t *message = malloc(RSD_MAX_MESSAGE);
    uint8_t *frame_buf = malloc(64 * 1024);
    if (message == NULL || frame_buf == NULL) {
        free(message);
        free(frame_buf);
        snprintf(err, errlen, "rsd: out of memory");
        return -1;
    }
    size_t used = 0;
    int got_settings = 0;
    for (;;) {
        h2_frame frame;
        int rc = h2_read_frame(fd, frame_buf, 64 * 1024, &frame);
        if (rc == -1) {
            snprintf(err, errlen, "rsd: read frame: %s", strerror(errno));
            goto fail;
        }
        if (rc == -2) {
            snprintf(err, errlen, "rsd: malformed frame");
            goto fail;
        }
        if (frame.type == H2_TYPE_SETTINGS && (frame.flags & 0x1) == 0) {
            (void)h2_write_frame(fd, H2_TYPE_SETTINGS, 0x1, 0, NULL, 0);
            got_settings = 1;
            break;
        }
        if (frame.type == H2_TYPE_GOAWAY) {
            snprintf(err, errlen, "rsd: device sent GOAWAY");
            goto fail;
        }
    }
    if (!got_settings) {
        snprintf(err, errlen, "rsd: no SETTINGS from device");
        goto fail;
    }

    /* Announce the peer; the device then pushes its Handshake as DATA. */
    {
        uint8_t handshake[512];
        size_t n = xpc_encode_handshake(handshake, sizeof(handshake), uuid,
                                        0x0100000000000006ULL);
        if (n == 0 || h2_write_frame(fd, H2_TYPE_DATA, 0, RSD_ROOT_STREAM, handshake,
                                     (uint32_t)n) != 0) {
            snprintf(err, errlen, "rsd: send handshake: %s", strerror(errno));
            goto fail;
        }
    }

    for (;;) {
        h2_frame frame;
        int rc = h2_read_frame(fd, frame_buf, 64 * 1024, &frame);
        if (rc == -1) {
            snprintf(err, errlen, "rsd: read frame: %s", strerror(errno));
            goto fail;
        }
        if (rc == -2) {
            snprintf(err, errlen, "rsd: malformed frame");
            goto fail;
        }
        if (frame.type == H2_TYPE_SETTINGS && (frame.flags & 0x1) == 0) {
            (void)h2_write_frame(fd, H2_TYPE_SETTINGS, 0x1, 0, NULL, 0);
            continue;
        }
        if (getenv("C11_RSD_DEBUG")) {
            fprintf(stderr, "rsd: frame type=%u flags=0x%02x stream=%u len=%u\n", frame.type,
                    frame.flags, frame.stream_id, frame.length);
        }
        if (frame.type == H2_TYPE_GOAWAY) {
            if (frame.length >= 8) {
                uint32_t last = ((uint32_t)frame.payload[0] << 24) |
                                ((uint32_t)frame.payload[1] << 16) |
                                ((uint32_t)frame.payload[2] << 8) | frame.payload[3];
                uint32_t code = ((uint32_t)frame.payload[4] << 24) |
                                ((uint32_t)frame.payload[5] << 16) |
                                ((uint32_t)frame.payload[6] << 8) | frame.payload[7];
                fprintf(stderr, "rsd: GOAWAY last_stream=%u code=%u debug=%.*s\n", last, code,
                        (int)(frame.length - 8), (const char *)frame.payload + 8);
            }
            snprintf(err, errlen, "rsd: device sent GOAWAY");
            goto fail;
        }
        if (frame.type == 3) { /* RST_STREAM */
            snprintf(err, errlen, "rsd: device reset a stream");
            goto fail;
        }
        if (frame.type != H2_TYPE_DATA || frame.length == 0) {
            continue;
        }
        if (used + frame.length > RSD_MAX_MESSAGE) {
            snprintf(err, errlen, "rsd: message exceeds %d bytes", RSD_MAX_MESSAGE);
            goto fail;
        }
        memcpy(message + used, frame.payload, frame.length);
        used += frame.length;

        xpc_message msg;
        if (xpc_decode_message(message, used, &msg, err, errlen) == 0) {
            if (getenv("C11_RSD_DEBUG")) {
                fprintf(stderr, "rsd: message flags=0x%x id=%llu keys=%zu type=%s\n", msg.flags,
                        (unsigned long long)msg.msg_id,
                        msg.body ? msg.body->pair_count : 0,
                        msg.body && xpc_dict_get(msg.body, "MessageType")
                            ? xpc_as_string(xpc_dict_get(msg.body, "MessageType"))
                            : "-");
            }
            if (msg.body != NULL && msg.body->pair_count > 0 &&
                xpc_dict_get(msg.body, "MessageType") != NULL) {
                int status = fill_handshake(&msg, out, err, errlen);
                xpc_free_message(&msg);
                free(message);
                free(frame_buf);
                return status;
            }
            xpc_free_message(&msg);
            used = 0;
            continue;
        }
        /* The message may span DATA frames; keep reading. */
    }
fail:
    free(message);
    free(frame_buf);
    return -1;
}

int rsd_handshake_from_fd(int fd, rsd_handshake *out, char *err, size_t errlen) {
    uint8_t uuid[16];
    if (rsd_default_uuid(uuid) != 0) {
        snprintf(err, errlen, "rsd: cannot derive the host id");
        return -1;
    }
    return rsd_handshake_from_fd_uuid(fd, uuid, out, err, errlen);
}

uint32_t rsd_service_port(const rsd_handshake *h, const char *name) {
    for (size_t i = 0; i < h->service_count; i++) {
        if (strcmp(h->services[i].name, name) == 0) {
            return h->services[i].port;
        }
    }
    return 0;
}
