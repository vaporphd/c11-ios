/*
 * c11-ios — src/control.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Loopback HTTP Control API: HID, screenshots and the app catalog over
 * HTTP/1.1. One connection per request; device calls are serialized.
 */

#ifndef C11_IOS_CONTROL_H
#define C11_IOS_CONTROL_H

#include <stddef.h>
#include <time.h>

#include "json.h"

typedef struct control_server control_server;

/* addr is "host:port"; port 0 picks a free one. */
control_server *control_start(const char *udid, const char *addr, char *err, size_t errlen);
void control_stop(control_server *server);
int control_port(const control_server *server);

/* One parsed request. Body points into the caller's buffer. */
typedef struct {
    char method[8];
    char path[256];
    char query[256];
    const char *body;
    size_t body_len;
    size_t content_length;
    int keep_alive;
    int has_content_length;
    int incomplete;
} control_request;

/* Parses the request line and headers of a complete header block. */
int control_parse_request(const char *data, size_t len, control_request *req, char *err,
                          size_t errlen);

/* Media hooks for the device process: /codec, /stream.au and the publisher and
 * stream counters merged into /health under "metrics". */
typedef void (*control_metrics_fn)(json_writer *w, void *ctx);
void control_set_metrics(control_server *server, control_metrics_fn fn, void *ctx);
void control_set_video(control_server *server, int width, int height);
/* control_publish_au feeds recording clients; it never blocks the caller and
 * drops the oldest access unit when a client falls behind. */
void control_publish_au(control_server *server, const void *data, size_t len, int keyframe);

/* Parses a JSON body; returns NULL with err on failure. */
json_value *control_json_body(const control_request *req, char *err, size_t errlen);


/* Returns the HID call counter and the wall-clock time of the last write, for
 * the capture watchdog. */
void control_hid_stats(control_server *s, uint64_t *calls, time_t *last_at);

/* Monotonic nanoseconds of the last tap request start, or 0. Used to split
 * the tap-to-feedback budget into device-side and sender-side halves. */
uint64_t control_last_touch_ns(void);

#endif /* C11_IOS_CONTROL_H */
