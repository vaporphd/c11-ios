/*
 * c11-ios — src/hid.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include "hid.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "rsd.h"
#include "tunnel.h"
#include "xpc_writer.h"

#define UNIVERSAL_SERVICE "com.apple.coredevice.hid.universalhidservice"
#define INDIGO_SERVICE "com.apple.coredevice.hid.indigo"

#define TOUCHSCREEN_SERVICE_ID 257
#define KEYBOARD_SERVICE_ID 512

#define TOUCHSCREEN_REPORT_ID 0x09
#define KEYBOARD_REPORT_ID 0x01
#define KEYBOARD_SHIFT_USAGE 0xE1

struct hid_session {
    tunnel_session tunnel;
    char udid[128];
    int uni_fd;
    int indigo_fd;
    pthread_mutex_t mu;
    uint64_t touch_ts;
    uint64_t msg_id;
    int touching;
    int warmed;
};

static int reconnect_locked(hid_session *s, char *err, size_t errlen);
static int send_digitizer(hid_session *s, double x, double y, int event, char *err,
                          size_t errlen);

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void put_timestamp(uint8_t *dst, uint64_t ts) {
    for (size_t i = 0; i < 6; i++) {
        dst[i] = (uint8_t)(ts >> (8 * i));
    }
}

int hid_touchscreen_report(uint8_t out[58], int down, uint16_t x, uint16_t y, uint64_t ts) {
    memset(out, 0, 58);
    out[0] = TOUCHSCREEN_REPORT_ID;
    out[1] = 1; /* one contact */
    out[2] = 5; /* max contacts */
    out[3] = down ? (uint8_t)(0xC0 | 2) : 0x02;
    out[4] = (uint8_t)x;
    out[5] = (uint8_t)(x >> 8);
    out[6] = (uint8_t)y;
    out[7] = (uint8_t)(y >> 8);
    out[40] = 0x02;
    put_timestamp(out + 44, ts);
    return 0;
}

size_t hid_keyboard_report(uint8_t out[39], const uint16_t *usages, size_t count, uint64_t ts) {
    memset(out, 0, 39);
    out[0] = KEYBOARD_REPORT_ID;
    for (size_t i = 0; i < count; i++) {
        if (usages[i] > 0xFF) {
            continue;
        }
        size_t byte_index = 1 + usages[i] / 8;
        if (byte_index >= 31) {
            continue;
        }
        out[byte_index] |= (uint8_t)(1u << (usages[i] % 8));
    }
    put_timestamp(out + 31, ts);
    return 39;
}

/* US-layout usages. iOS maps them through the active input source. */
static int unshifted_usage(char c, uint16_t *usage) {
    switch (c) {
    case 'a': *usage = 0x04; return 1;
    case 'b': *usage = 0x05; return 1;
    case 'c': *usage = 0x06; return 1;
    case 'd': *usage = 0x07; return 1;
    case 'e': *usage = 0x08; return 1;
    case 'f': *usage = 0x09; return 1;
    case 'g': *usage = 0x0a; return 1;
    case 'h': *usage = 0x0b; return 1;
    case 'i': *usage = 0x0c; return 1;
    case 'j': *usage = 0x0d; return 1;
    case 'k': *usage = 0x0e; return 1;
    case 'l': *usage = 0x0f; return 1;
    case 'm': *usage = 0x10; return 1;
    case 'n': *usage = 0x11; return 1;
    case 'o': *usage = 0x12; return 1;
    case 'p': *usage = 0x13; return 1;
    case 'q': *usage = 0x14; return 1;
    case 'r': *usage = 0x15; return 1;
    case 's': *usage = 0x16; return 1;
    case 't': *usage = 0x17; return 1;
    case 'u': *usage = 0x18; return 1;
    case 'v': *usage = 0x19; return 1;
    case 'w': *usage = 0x1a; return 1;
    case 'x': *usage = 0x1b; return 1;
    case 'y': *usage = 0x1c; return 1;
    case 'z': *usage = 0x1d; return 1;
    case '1': *usage = 0x1e; return 1;
    case '2': *usage = 0x1f; return 1;
    case '3': *usage = 0x20; return 1;
    case '4': *usage = 0x21; return 1;
    case '5': *usage = 0x22; return 1;
    case '6': *usage = 0x23; return 1;
    case '7': *usage = 0x24; return 1;
    case '8': *usage = 0x25; return 1;
    case '9': *usage = 0x26; return 1;
    case '0': *usage = 0x27; return 1;
    case '\n': *usage = 0x28; return 1;
    case '\t': *usage = 0x2b; return 1;
    case ' ': *usage = 0x2c; return 1;
    case '-': *usage = 0x2d; return 1;
    case '=': *usage = 0x2e; return 1;
    case '[': *usage = 0x2f; return 1;
    case ']': *usage = 0x30; return 1;
    case '\\': *usage = 0x31; return 1;
    case ';': *usage = 0x33; return 1;
    case '\'': *usage = 0x34; return 1;
    case '`': *usage = 0x35; return 1;
    case ',': *usage = 0x36; return 1;
    case '.': *usage = 0x37; return 1;
    case '/': *usage = 0x38; return 1;
    default: return 0;
    }
}

int hid_key_usage(char c, uint16_t *usage, int *shift) {
    *shift = 0;
    if (c >= 'A' && c <= 'Z') {
        c = (char)(c + ('a' - 'A'));
        *shift = 1;
    }
    if (unshifted_usage(c, usage)) {
        return 1;
    }
    switch (c) {
    case '~': *usage = 0x35; break;
    case '!': *usage = 0x1e; break;
    case '@': *usage = 0x1f; break;
    case '#': *usage = 0x20; break;
    case '$': *usage = 0x21; break;
    case '%': *usage = 0x22; break;
    case '^': *usage = 0x23; break;
    case '&': *usage = 0x24; break;
    case '*': *usage = 0x25; break;
    case '(': *usage = 0x26; break;
    case ')': *usage = 0x27; break;
    case '_': *usage = 0x2d; break;
    case '+': *usage = 0x2e; break;
    case '{': *usage = 0x2f; break;
    case '}': *usage = 0x30; break;
    case '|': *usage = 0x31; break;
    case ':': *usage = 0x33; break;
    case '"': *usage = 0x34; break;
    case '<': *usage = 0x36; break;
    case '>': *usage = 0x37; break;
    case '?': *usage = 0x38; break;
    default: return 0;
    }
    *shift = 1;
    return 1;
}

typedef struct {
    const char *name;
    uint16_t usage_page;
    uint16_t usage_code;
    int hold_ms;
} named_button;

static int find_button(const char *name, named_button *out) {
    static const named_button buttons[] = {
        {"home", 0x0C, 0x40, 50},
        {"lock", 0x0C, 0x30, 50},
        {"volume-up", 0x0C, 0xE9, 50},
        {"volume-down", 0x0C, 0xEA, 50},
        {"mute", 0x0C, 0xE2, 50},
        {"siri", 0x0C, 0xCF, 1000},
    };
    for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); i++) {
        if (strcmp(buttons[i].name, name) == 0) {
            *out = buttons[i];
            return 1;
        }
    }
    return 0;
}

static int connect_services(hid_session *s, char *err, size_t errlen) {
    if (tunnel_service_connect(&s->tunnel, UNIVERSAL_SERVICE, &s->uni_fd, err, errlen) != 0) {
        return -1;
    }
    if (tunnel_service_connect(&s->tunnel, INDIGO_SERVICE, &s->indigo_fd, err, errlen) != 0) {
        close(s->uni_fd);
        s->uni_fd = -1;
        return -1;
    }
    return 0;
}

hid_session *hid_session_open(const char *udid, char *err, size_t errlen) {
    hid_session *s = calloc(1, sizeof(*s));
    if (s == NULL) {
        snprintf(err, errlen, "hid: out of memory");
        return NULL;
    }
    s->uni_fd = -1;
    s->indigo_fd = -1;
    s->msg_id = 1;
    snprintf(s->udid, sizeof(s->udid), "%s", udid);
    pthread_mutex_init(&s->mu, NULL);
    if (tunnel_open(s->udid, &s->tunnel, err, errlen) != 0) {
        pthread_mutex_destroy(&s->mu);
        free(s);
        return NULL;
    }
    if (connect_services(s, err, errlen) != 0) {
        tunnel_close(&s->tunnel);
        pthread_mutex_destroy(&s->mu);
        free(s);
        return NULL;
    }
    return s;
}

void hid_session_close(hid_session *s) {
    if (s == NULL) {
        return;
    }
    if (s->uni_fd >= 0) {
        close(s->uni_fd);
    }
    if (s->indigo_fd >= 0) {
        close(s->indigo_fd);
    }
    tunnel_close(&s->tunnel);
    pthread_mutex_destroy(&s->mu);
    free(s);
}

static int send_frame(hid_session *s, int fd, const uint8_t *body, size_t body_len, char *err,
                      size_t errlen) {
    uint8_t frame[2048];
    uint64_t id = s->msg_id;
    s->msg_id += 2;
    size_t frame_len = xpcw_wrap(frame, sizeof(frame),
                                 XPC_FLAG_ALWAYS_SET | XPC_FLAG_DATA_PRESENT, id, body, body_len);
    if (frame_len == 0) {
        snprintf(err, errlen, "hid: frame too large");
        return -1;
    }
    return rsd_send(fd, frame, frame_len, err, errlen);
}

static int send_universal(hid_session *s, const uint8_t *report, size_t len, uint16_t service_id,
                          char *err, size_t errlen) {
    uint8_t body[1024];
    xpc_writer w;
    xpcw_init(&w, body, sizeof(body));
    xpcw_payload_header(&w);
    xpc_dict_token root, payload, send;
    xpcw_dict_open(&w, 3, &root);
    xpcw_key(&w, "featureIdentifier");
    xpcw_string(&w, "com.apple.coredevice.feature.remote.universalhidservice");
    xpcw_key(&w, "messageType");
    xpcw_string(&w, "Request");
    xpcw_key(&w, "payload");
    xpcw_dict_open(&w, 1, &payload);
    xpcw_key(&w, "send");
    xpcw_dict_open(&w, 2, &send);
    xpcw_key(&w, "_0");
    xpcw_data(&w, report, len);
    xpcw_key(&w, "_1");
    xpcw_uint64(&w, service_id);
    xpcw_dict_close(&w, send);
    xpcw_dict_close(&w, payload);
    xpcw_dict_close(&w, root);
    if (!w.ok) {
        snprintf(err, errlen, "hid: request too large");
        return -1;
    }
    return send_frame(s, s->uni_fd, body, w.len, err, errlen);
}

static int send_button_event(hid_session *s, const named_button *b, int state, char *err,
                             size_t errlen) {
    uint8_t body[512];
    xpc_writer w;
    xpcw_init(&w, body, sizeof(body));
    xpcw_payload_header(&w);
    xpc_dict_token root, payload;
    xpcw_dict_open(&w, 3, &root);
    xpcw_key(&w, "messageType");
    xpcw_string(&w, "IndigoButtonEvent");
    xpcw_key(&w, "payload");
    xpcw_dict_open(&w, 3, &payload);
    xpcw_key(&w, "state");
    xpcw_uint64(&w, (uint64_t)state);
    xpcw_key(&w, "usagePage");
    xpcw_uint64(&w, b->usage_page);
    xpcw_key(&w, "usageCode");
    xpcw_uint64(&w, b->usage_code);
    xpcw_dict_close(&w, payload);
    xpcw_key(&w, "featureIdentifier");
    xpcw_string(&w, "com.apple.coredevice.feature.remote.hid.button");
    xpcw_dict_close(&w, root);
    if (!w.ok) {
        snprintf(err, errlen, "hid: button request too large");
        return -1;
    }
    return send_frame(s, s->indigo_fd, body, w.len, err, errlen);
}

static int send_digitizer(hid_session *s, double x, double y, int event, char *err,
                          size_t errlen) {
    uint8_t body[1024];
    xpc_writer w;
    xpcw_init(&w, body, sizeof(body));
    xpcw_payload_header(&w);
    xpc_dict_token root, payload, point;
    xpcw_dict_open(&w, 3, &root);
    xpcw_key(&w, "messageType");
    xpcw_string(&w, "IndigoDigitizerEvent");
    xpcw_key(&w, "payload");
    xpcw_dict_open(&w, 4, &payload);
    xpcw_key(&w, "pointOne");
    xpcw_dict_open(&w, 2, &point);
    xpcw_key(&w, "x");
    xpcw_double(&w, x);
    xpcw_key(&w, "y");
    xpcw_double(&w, y);
    xpcw_dict_close(&w, point);
    xpcw_key(&w, "eventType");
    xpcw_uint64(&w, (uint64_t)event);
    xpcw_key(&w, "edge");
    xpcw_uint64(&w, 0);
    xpcw_key(&w, "target");
    xpcw_uint64(&w, 0);
    xpcw_dict_close(&w, payload);
    xpcw_key(&w, "featureIdentifier");
    xpcw_string(&w, "com.apple.coredevice.feature.remote.hid.digitizer");
    xpcw_dict_close(&w, root);
    if (!w.ok) {
        snprintf(err, errlen, "hid: digitizer request too large");
        return -1;
    }
    if (getenv("C11_HID_DEBUG")) {
        fprintf(stderr, "hid: digitizer event=%d x=%.6f y=%.6f len=%zu\n", event, x, y, w.len);
        for (size_t i = 0; i < w.len; i++) {
            fprintf(stderr, "%02x", body[i]);
        }
        fprintf(stderr, "\n");
    }
    return send_frame(s, s->indigo_fd, body, w.len, err, errlen);
}

/* The universal touchscreen surface is not authenticated while the media
 * stream is owned by another session, but the Indigo digitizer accepts taps
 * unconditionally. 0 = start, 1 = position, 2 = end. */
static int touch_event_locked(hid_session *s, int type, uint16_t x, uint16_t y, char *err,
                              size_t errlen) {
    double fx = (double)x / 65535.0;
    double fy = (double)y / 65535.0;
    int event;
    if (type == 0) {
        event = s->touching ? 1 : 0;
        s->touching = 1;
    } else {
        event = 2;
        s->touching = 0;
    }
    int rc = send_digitizer(s, fx, fy, event, err, errlen);
    if (rc != 0) {
        if (reconnect_locked(s, err, errlen) != 0) {
            return -1;
        }
        rc = send_digitizer(s, fx, fy, event, err, errlen);
    }
    return rc;
}

/* Rebuild both service connections after a broken send. Caller holds mu. */
static int reconnect_locked(hid_session *s, char *err, size_t errlen) {
    if (s->uni_fd >= 0) {
        close(s->uni_fd);
    }
    if (s->indigo_fd >= 0) {
        close(s->indigo_fd);
    }
    s->uni_fd = -1;
    s->indigo_fd = -1;
    tunnel_close(&s->tunnel);
    if (tunnel_open(s->udid, &s->tunnel, err, errlen) != 0) {
        return -1;
    }
    return connect_services(s, err, errlen);
}

/* dtuhidd drops the first digitizer gesture after a connection; an end event
 * without a start is ignored and burns that slot. Warm the service once, then
 * the first real touch does not pay for it. Caller holds s->mu. */
static void hid_warm_locked(hid_session *s) {
    if (s->warmed) {
        return;
    }
    char ignored[128] = {0};
    int wr = send_digitizer(s, 0.5, 0.5, 0, ignored, sizeof(ignored));
    usleep(60 * 1000);
    int we = send_digitizer(s, 0.5, 0.5, 2, ignored, sizeof(ignored));
    if (getenv("C11_HID_DEBUG")) {
        fprintf(stderr, "hid: warmup start=%d end=%d (%s)\n", wr, we, ignored);
    }
    /* No extra settle sleep here: hid_warm_locked runs under s->mu, so it
     * would block the first real touch for a full second. The warm gesture
     * already consumed dtuhidd's dropped-gesture slot. */
    s->warmed = 1;
}

int hid_session_warm(hid_session *s) {
    if (s == NULL) {
        return -1;
    }
    pthread_mutex_lock(&s->mu);
    hid_warm_locked(s);
    pthread_mutex_unlock(&s->mu);
    return 0;
}

int hid_session_touch(hid_session *s, int type, uint16_t x, uint16_t y, char *err, size_t errlen) {
    if (s == NULL) {
        snprintf(err, errlen, "hid: no session");
        return -1;
    }
    if (type < 0 || type > 2) {
        snprintf(err, errlen, "hid: unknown touch type %d", type);
        return -1;
    }
    pthread_mutex_lock(&s->mu);
    hid_warm_locked(s);
    int rc = touch_event_locked(s, type == 1 ? 1 : 0, x, y, err, errlen);
    pthread_mutex_unlock(&s->mu);
    if (rc != 0) {
        return -1;
    }
    if (type == 2) {
        /* Hold the contact for the shortest time iOS still reads as a tap.
         * The release is what the app acts on, so this hold sits directly in
         * the tap-to-frame latency. */
        int hold_ms = 20;
        const char *env = getenv("C11_HID_TAP_HOLD_MS");
        if (env != NULL) {
            hold_ms = atoi(env);
        }
        if (hold_ms < 10) {
            hold_ms = 10;
        }
        usleep((useconds_t)hold_ms * 1000);
        pthread_mutex_lock(&s->mu);
        rc = touch_event_locked(s, 1, x, y, err, errlen);
        pthread_mutex_unlock(&s->mu);
    }
    return rc;
}

int hid_session_button(hid_session *s, const char *name, const char *state, char *err,
                       size_t errlen) {
    if (s == NULL) {
        snprintf(err, errlen, "hid: no session");
        return -1;
    }
    named_button b;
    if (!find_button(name, &b)) {
        snprintf(err, errlen, "hid: unknown button %s", name);
        return -1;
    }
    int down = strcmp(state, "press") == 0 || strcmp(state, "down") == 0;
    int up = strcmp(state, "press") == 0 || strcmp(state, "up") == 0;
    if (!down && !up) {
        if (strcmp(state, "canceled") == 0) {
            return 0;
        }
        snprintf(err, errlen, "hid: unknown button state %s", state);
        return -1;
    }
    pthread_mutex_lock(&s->mu);
    int rc = 0;
    if (down) {
        rc = send_button_event(s, &b, 1, err, errlen);
    }
    pthread_mutex_unlock(&s->mu);
    if (rc != 0) {
        return rc;
    }
    if (strcmp(state, "press") == 0) {
        int hold = b.hold_ms > 0 ? b.hold_ms : 50;
        usleep((useconds_t)hold * 1000);
    }
    if (up) {
        pthread_mutex_lock(&s->mu);
        rc = send_button_event(s, &b, 2, err, errlen);
        pthread_mutex_unlock(&s->mu);
    }
    return rc;
}

int hid_session_key(hid_session *s, const uint16_t *usages, size_t count, char *err,
                    size_t errlen) {
    if (s == NULL) {
        snprintf(err, errlen, "hid: no session");
        return -1;
    }
    uint8_t report[39];
    hid_keyboard_report(report, usages, count, now_ns());
    pthread_mutex_lock(&s->mu);
    int rc = send_universal(s, report, sizeof(report), KEYBOARD_SERVICE_ID, err, errlen);
    pthread_mutex_unlock(&s->mu);
    return rc;
}

int hid_session_text(hid_session *s, const char *text, char *err, size_t errlen) {
    if (s == NULL || text == NULL) {
        snprintf(err, errlen, "hid: no text");
        return -1;
    }
    for (size_t i = 0; text[i] != '\0'; i++) {
        uint16_t usage = 0;
        int shift = 0;
        if (!hid_key_usage(text[i], &usage, &shift)) {
            snprintf(err, errlen, "hid: cannot type '%c' at position %zu", text[i], i);
            return -1;
        }
        if (shift) {
            uint16_t held = KEYBOARD_SHIFT_USAGE;
            if (hid_session_key(s, &held, 1, err, errlen) != 0) {
                return -1;
            }
            usleep(40 * 1000);
            uint16_t both[2] = {KEYBOARD_SHIFT_USAGE, usage};
            if (hid_session_key(s, both, 2, err, errlen) != 0) {
                return -1;
            }
        } else if (hid_session_key(s, &usage, 1, err, errlen) != 0) {
            return -1;
        }
        if (hid_session_key(s, NULL, 0, err, errlen) != 0) {
            return -1;
        }
        usleep(20 * 1000);
    }
    return 0;
}
