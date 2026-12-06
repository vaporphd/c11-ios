/*
 * c11-ios — src/rsd.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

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

int rsd_handshake_from_fd(int fd, rsd_handshake *out, char *err, size_t errlen) {
    memset(out, 0, sizeof(*out));
    struct timeval tv = {.tv_sec = RSD_READ_TIMEOUT_SEC, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (h2_send_preface(fd) != 0) {
        snprintf(err, errlen, "rsd: send preface: %s", strerror(errno));
        return -1;
    }

    uint8_t *message = malloc(RSD_MAX_MESSAGE);
    if (message == NULL) {
        snprintf(err, errlen, "rsd: out of memory");
        return -1;
    }
    size_t used = 0;
    uint8_t frame_buf[64 * 1024];
    for (;;) {
        h2_frame frame;
        int rc = h2_read_frame(fd, frame_buf, sizeof(frame_buf), &frame);
        if (rc == -1) {
            snprintf(err, errlen, "rsd: read frame: %s", strerror(errno));
            free(message);
            return -1;
        }
        if (rc == -2) {
            snprintf(err, errlen, "rsd: malformed frame");
            free(message);
            return -1;
        }
        if (frame.type == H2_TYPE_SETTINGS && (frame.flags & 0x1) == 0) {
            /* Acknowledge the device settings so it can proceed. */
            (void)h2_write_frame(fd, H2_TYPE_SETTINGS, 0x1, 0, NULL, 0);
            continue;
        }
        if (frame.type != H2_TYPE_DATA || frame.length == 0) {
            continue;
        }
        if (used + frame.length > RSD_MAX_MESSAGE) {
            snprintf(err, errlen, "rsd: message exceeds %d bytes", RSD_MAX_MESSAGE);
            free(message);
            return -1;
        }
        memcpy(message + used, frame.payload, frame.length);
        used += frame.length;

        xpc_message msg;
        if (xpc_decode_message(message, used, &msg, err, errlen) == 0) {
            int status = fill_handshake(&msg, out, err, errlen);
            xpc_free_message(&msg);
            free(message);
            return status;
        }
        /* The message may span DATA frames; keep reading. */
    }
}

uint32_t rsd_service_port(const rsd_handshake *h, const char *name) {
    for (size_t i = 0; i < h->service_count; i++) {
        if (strcmp(h->services[i].name, name) == 0) {
            return h->services[i].port;
        }
    }
    return 0;
}
