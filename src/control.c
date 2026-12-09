/*
 * c11-ios — src/control.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include "control.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "apps.h"
#include "axp.h"
#include "crash.h"
#include "hid.h"
#include "process.h"
#include "screenshot.h"
#include "syslog.h"

#define MAX_HEADER 65536
#define MAX_BODY (1024 * 1024)

#define CONTROL_AU_SLOTS 64

typedef struct {
    uint8_t *data;
    size_t len;
    int keyframe;
} control_au;

struct control_server {
    char udid[128];
    int listen_fd;
    int port;
    pthread_t accept_thread;
    pthread_mutex_t mu;
    /* Serializes AX walks without holding mu: a DTX read timeout must not
     * freeze /health, /touch and the rest of the control API. */
    pthread_mutex_t ax_mu;
    /* Serializes HID writes without holding mu: a slow SSL write must not
     * block health checks or other requests. */
    pthread_mutex_t hid_mu;
    pthread_mutex_t hid_stats_mu;
    uint64_t hid_calls;
    uint64_t hid_slow;
    uint64_t hid_max_ms;
    uint64_t hid_last_ms;
    time_t hid_last_at;
    pthread_cond_t done;
    int refs;
    int stopping;
    time_t started;
    hid_session *hid;
    screenshot_session *shot;
    axp_session *axp;
    process_session *proc;

    /* Media: /codec, /stream.au and /health metrics. */
    int width;
    int height;
    control_metrics_fn metrics;
    void *metrics_ctx;
    control_au au[CONTROL_AU_SLOTS];
    uint64_t au_seq;
    pthread_mutex_t au_mu;
    pthread_cond_t au_cv;
};

typedef struct {
    control_server *server;
    int fd;
} client_arg;

static int write_all(int fd, const void *data, size_t len) {
    const char *p = data;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static const char *status_reason(int status) {
    switch (status) {
    case 200: return "OK";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 413: return "Payload Too Large";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    default: return "Error";
    }
}

static void send_response(int fd, int status, const char *content_type, const char *body,
                          size_t len) {
    char header[512];
    int n = snprintf(header, sizeof(header),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Cache-Control: no-store\r\n"
                     "Connection: close\r\n"
                     "\r\n",
                     status, status_reason(status),
                     content_type ? content_type : "application/json", len);
    if (n <= 0) {
        return;
    }
    if (write_all(fd, header, (size_t)n) != 0) {
        return;
    }
    if (len > 0) {
        (void)write_all(fd, body, len);
    }
}

static void send_error(int fd, int status, const char *message) {
    json_writer w;
    jw_init(&w);
    jw_object_open(&w);
    jw_element(&w);
    jw_key(&w, "error");
    jw_string(&w, message);
    jw_object_close(&w);
    send_response(fd, status, "application/json", w.buf, w.len);
    jw_free(&w);
}

static void send_json(int fd, int status, json_writer *w) {
    send_response(fd, status, "application/json", w->buf, w->len);
}

static size_t find_header_end(const char *data, size_t len) {
    for (size_t i = 0; i + 3 < len; i++) {
        if (data[i] == '\r' && data[i + 1] == '\n' && data[i + 2] == '\r' && data[i + 3] == '\n') {
            return i + 4;
        }
    }
    return 0;
}

static int ci_equal(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) {
            return 0;
        }
    }
    return 1;
}

int control_parse_request(const char *data, size_t len, control_request *req, char *err,
                          size_t errlen) {
    memset(req, 0, sizeof(*req));
    size_t header_end = find_header_end(data, len);
    if (header_end == 0) {
        snprintf(err, errlen, "incomplete headers");
        return -1;
    }

    const char *line_end = NULL;
    for (size_t i = 0; i + 1 < header_end; i++) {
        if (data[i] == '\r' && data[i + 1] == '\n') {
            line_end = data + i;
            break;
        }
    }
    if (line_end == NULL) {
        snprintf(err, errlen, "bad request line");
        return -1;
    }

    /* METHOD SP TARGET SP VERSION */
    const char *p = data;
    const char *sp1 = memchr(p, ' ', (size_t)(line_end - p));
    if (sp1 == NULL) {
        snprintf(err, errlen, "bad request line");
        return -1;
    }
    size_t method_len = (size_t)(sp1 - p);
    if (method_len == 0 || method_len >= sizeof(req->method)) {
        snprintf(err, errlen, "bad method");
        return -1;
    }
    memcpy(req->method, p, method_len);
    req->method[method_len] = '\0';

    const char *target = sp1 + 1;
    const char *sp2 = memchr(target, ' ', (size_t)(line_end - target));
    if (sp2 == NULL) {
        snprintf(err, errlen, "bad request line");
        return -1;
    }
    size_t target_len = (size_t)(sp2 - target);
    if (target_len == 0 || target_len >= sizeof(req->path) + sizeof(req->query)) {
        snprintf(err, errlen, "target too long");
        return -1;
    }
    const char *q = memchr(target, '?', target_len);
    size_t path_len = q ? (size_t)(q - target) : target_len;
    if (path_len >= sizeof(req->path)) {
        snprintf(err, errlen, "path too long");
        return -1;
    }
    memcpy(req->path, target, path_len);
    req->path[path_len] = '\0';
    if (q != NULL) {
        size_t query_len = target_len - path_len - 1;
        if (query_len >= sizeof(req->query)) {
            snprintf(err, errlen, "query too long");
            return -1;
        }
        memcpy(req->query, q + 1, query_len);
        req->query[query_len] = '\0';
    }

    const char *version = sp2 + 1;
    int http11 = (size_t)(line_end - version) == 8 && memcmp(version, "HTTP/1.1", 8) == 0;
    req->keep_alive = http11;

    size_t content_length = 0;
    const char *h = line_end + 2;
    while (h + 1 < data + header_end - 2) {
        const char *eol = NULL;
        for (const char *i = h; i + 1 < data + header_end; i++) {
            if (i[0] == '\r' && i[1] == '\n') {
                eol = i;
                break;
            }
        }
        if (eol == NULL || eol == h) {
            break;
        }
        const char *colon = memchr(h, ':', (size_t)(eol - h));
        if (colon != NULL) {
            const char *value = colon + 1;
            while (value < eol && (*value == ' ' || *value == '\t')) {
                value++;
            }
            const char *vstart = value;
            while (value < eol && *value != ' ' && *value != '\t' && *value != '\r') {
                value++;
            }
            size_t n = (size_t)(value - vstart);
            size_t name_len = (size_t)(colon - h);
            if (name_len == 14 && ci_equal(h, "content-length", 14)) {
                char tmp[16];
                if (n == 0 || n >= sizeof(tmp)) {
                    snprintf(err, errlen, "bad content-length");
                    return -1;
                }
                memcpy(tmp, vstart, n);
                tmp[n] = '\0';
                char *end = NULL;
                unsigned long long cl = strtoull(tmp, &end, 10);
                if (end == tmp || *end != '\0' || cl > MAX_BODY) {
                    snprintf(err, errlen, "bad content-length");
                    return -1;
                }
                content_length = (size_t)cl;
                req->has_content_length = 1;
            } else if (name_len == 10 && ci_equal(h, "connection", 10)) {
                if (n == 5 && ci_equal(vstart, "close", 5)) {
                    req->keep_alive = 0;
                } else if (n == 10 && ci_equal(vstart, "keep-alive", 10)) {
                    req->keep_alive = 1;
                }
            }
        }
        h = eol + 2;
    }

    req->content_length = content_length;
    size_t available = len - header_end;
    req->body = data + header_end;
    req->body_len = available < content_length ? available : content_length;
    req->incomplete = available < content_length;
    return 0;
}

json_value *control_json_body(const control_request *req, char *err, size_t errlen) {
    if (req->body_len == 0) {
        snprintf(err, errlen, "empty body");
        return NULL;
    }
    return json_parse(req->body, req->body_len, err, errlen);
}

static hid_session *device_hid(control_server *s, char *err, size_t errlen) {
    if (s->hid != NULL) {
        return s->hid;
    }
    s->hid = hid_session_open(s->udid, err, errlen);
    return s->hid;
}

/* hid_session_get returns the HID session while the caller holds hid_mu. The
 * open itself runs without mu so a slow handshake does not block the API. */
static hid_session *hid_session_get(control_server *s, char *err, size_t errlen) {
    pthread_mutex_lock(&s->mu);
    hid_session *hid = s->hid;
    pthread_mutex_unlock(&s->mu);
    if (hid != NULL) {
        return hid;
    }
    hid = hid_session_open(s->udid, err, errlen);
    if (hid == NULL) {
        return NULL;
    }
    pthread_mutex_lock(&s->mu);
    if (s->hid == NULL) {
        s->hid = hid;
    } else {
        hid_session_close(hid);
        hid = s->hid;
    }
    pthread_mutex_unlock(&s->mu);
    return hid;
}

static screenshot_session *device_shot(control_server *s, char *err, size_t errlen) {
    if (s->shot != NULL) {
        return s->shot;
    }
    s->shot = screenshot_session_open(s->udid, err, errlen);
    return s->shot;
}

static int parse_uint16(const json_value *v, uint16_t *out) {
    int n = 0;
    if (json_int(v, &n) != 0 || n < 0 || n > 65535) {
        return -1;
    }
    *out = (uint16_t)n;
    return 0;
}

/* Last touch request start, in monotonic milliseconds. The device side of the
 * tap latency (touch handled by the OS, screen redrawn and captured, access
 * unit written) is what remains after the control ack; measuring it here keeps
 * the sender pipeline honest instead of guessing. */
static uint64_t g_touch_start_ns;

uint64_t control_last_touch_ns(void) {
    return __atomic_load_n(&g_touch_start_ns, __ATOMIC_RELAXED);
}

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static void record_hid(control_server *s, uint64_t ms) {
    pthread_mutex_lock(&s->hid_stats_mu);
    s->hid_calls++;
    s->hid_last_ms = ms;
    s->hid_last_at = time(NULL);
    if (ms >= 100) {
        s->hid_slow++;
    }
    if (ms > s->hid_max_ms) {
        s->hid_max_ms = ms;
    }
    pthread_mutex_unlock(&s->hid_stats_mu);
}

static void handle_button(control_server *s, int fd, const control_request *req) {
    char err[512] = {0};
    json_value *body = control_json_body(req, err, sizeof(err));
    if (body == NULL) {
        send_error(fd, 400, err);
        return;
    }
    const char *name = json_string(json_get(body, "name"));
    const char *state = json_string(json_get(body, "state"));
    if (name == NULL) {
        json_free(body);
        send_error(fd, 400, "name is required");
        return;
    }
    if (state == NULL) {
        state = "press";
    }
    uint64_t hid_started = now_ms();
    pthread_mutex_lock(&s->hid_mu);
    hid_session *hid = hid_session_get(s, err, sizeof(err));
    int rc = hid ? hid_session_button(hid, name, state, err, sizeof(err)) : -1;
    pthread_mutex_unlock(&s->hid_mu);
    record_hid(s, now_ms() - hid_started);
    json_free(body);
    if (rc != 0) {
        send_error(fd, 503, err);
        return;
    }
    send_response(fd, 204, "application/json", "", 0);
}

static void handle_touch(control_server *s, int fd, const control_request *req) {
    char err[512] = {0};
    json_value *body = control_json_body(req, err, sizeof(err));
    if (body == NULL) {
        send_error(fd, 400, err);
        return;
    }
    const char *type = json_string(json_get(body, "type"));
    uint16_t x = 0, y = 0;
    int touch_type = -1;
    if (type != NULL && strcmp(type, "contact") == 0) {
        touch_type = 0;
    } else if (type != NULL && strcmp(type, "release") == 0) {
        touch_type = 1;
    } else if (type != NULL && strcmp(type, "tap") == 0) {
        touch_type = 2;
    }
    if (touch_type < 0 || parse_uint16(json_get(body, "x"), &x) != 0 ||
        parse_uint16(json_get(body, "y"), &y) != 0) {
        json_free(body);
        send_error(fd, 400, "type, x and y are required");
        return;
    }
    /* A tap is what the latency budget measures; record when it starts so the
     * device-side reaction (redraw, capture, encoder) can be subtracted. */
    if (touch_type == 2) {
        __atomic_store_n(&g_touch_start_ns, now_ns(), __ATOMIC_RELAXED);
    }
    uint64_t hid_started = now_ms();
    pthread_mutex_lock(&s->hid_mu);
    hid_session *hid = hid_session_get(s, err, sizeof(err));
    int rc = hid ? hid_session_touch(hid, touch_type, x, y, err, sizeof(err)) : -1;
    pthread_mutex_unlock(&s->hid_mu);
    record_hid(s, now_ms() - hid_started);
    json_free(body);
    if (rc != 0) {
        send_error(fd, 503, err);
        return;
    }
    send_response(fd, 204, "application/json", "", 0);
}

static void handle_key(control_server *s, int fd, const control_request *req) {
    char err[512] = {0};
    json_value *body = control_json_body(req, err, sizeof(err));
    if (body == NULL) {
        send_error(fd, 400, err);
        return;
    }
    const json_value *usages = json_get(body, "usages");
    if (usages != NULL && usages->type == JSON_NULL) {
        /* An empty key set is how a client releases every held key; accept
         * both [] and null for it. */
        usages = NULL;
    }
    if (usages != NULL && usages->type != JSON_ARRAY) {
        json_free(body);
        send_error(fd, 400, "usages must be an array");
        return;
    }
    uint16_t *list = NULL;
    size_t count = 0;
    if (usages != NULL) {
        count = usages->item_count;
        list = calloc(count ? count : 1, sizeof(*list));
        if (list == NULL) {
            json_free(body);
            send_error(fd, 500, "out of memory");
            return;
        }
        for (size_t i = 0; i < count; i++) {
            int n = 0;
            if (json_int(usages->items[i], &n) != 0 || n < 0 || n > 65535) {
                free(list);
                json_free(body);
                send_error(fd, 400, "bad usage");
                return;
            }
            list[i] = (uint16_t)n;
        }
    }
    uint64_t hid_started = now_ms();
    pthread_mutex_lock(&s->hid_mu);
    hid_session *hid = hid_session_get(s, err, sizeof(err));
    int rc = hid ? hid_session_key(hid, list, count, err, sizeof(err)) : -1;
    pthread_mutex_unlock(&s->hid_mu);
    record_hid(s, now_ms() - hid_started);
    free(list);
    json_free(body);
    if (rc != 0) {
        send_error(fd, 503, err);
        return;
    }
    send_response(fd, 204, "application/json", "", 0);
}

static void handle_text(control_server *s, int fd, const control_request *req) {
    char err[512] = {0};
    json_value *body = control_json_body(req, err, sizeof(err));
    if (body == NULL) {
        send_error(fd, 400, err);
        return;
    }
    const char *text = json_string(json_get(body, "text"));
    if (text == NULL) {
        json_free(body);
        send_error(fd, 400, "text is required");
        return;
    }
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (*p >= 0x80) {
            json_free(body);
            send_error(fd, 400, "text must be ASCII");
            return;
        }
    }
    uint64_t hid_started = now_ms();
    pthread_mutex_lock(&s->hid_mu);
    hid_session *hid = hid_session_get(s, err, sizeof(err));
    int rc = hid ? hid_session_text(hid, text, err, sizeof(err)) : -1;
    pthread_mutex_unlock(&s->hid_mu);
    record_hid(s, now_ms() - hid_started);
    json_free(body);
    if (rc != 0) {
        send_error(fd, 503, err);
        return;
    }
    send_response(fd, 204, "application/json", "", 0);
}

static void handle_screenshot(control_server *s, int fd) {
    char err[512] = {0};
    char *png = NULL;
    size_t len = 0;
    pthread_mutex_lock(&s->mu);
    screenshot_session *shot = device_shot(s, err, sizeof(err));
    int rc = shot ? screenshot_session_capture(shot, &png, &len, err, sizeof(err)) : -1;
    pthread_mutex_unlock(&s->mu);
    if (rc != 0) {
        send_error(fd, 503, err);
        return;
    }
    send_response(fd, 200, "image/png", png, len);
    free(png);
}

static void handle_apps(control_server *s, int fd) {
    (void)s;
    char err[512] = {0};
    app_entry *apps = NULL;
    size_t count = 0;
    if (apps_list(s->udid, &apps, &count, err, sizeof(err)) != 0) {
        send_error(fd, 503, err);
        return;
    }
    json_writer w;
    jw_init(&w);
    jw_array_open(&w);
    for (size_t i = 0; i < count; i++) {
        jw_element(&w);
        jw_object_open(&w);
        jw_element(&w);
        jw_key(&w, "bundle_id");
        jw_string(&w, apps[i].bundle_id ? apps[i].bundle_id : "");
        jw_element(&w);
        jw_key(&w, "name");
        jw_string(&w, apps[i].name ? apps[i].name : "");
        jw_element(&w);
        jw_key(&w, "version");
        jw_string(&w, apps[i].version ? apps[i].version : "");
        jw_object_close(&w);
    }
    jw_array_close(&w);
    apps_free(apps, count);
    send_json(fd, 200, &w);
    jw_free(&w);
}

static int server_stopping(control_server *s);

static void handle_health(control_server *s, int fd) {
    json_writer w;
    jw_init(&w);
    jw_object_open(&w);
    jw_element(&w);
    jw_key(&w, "status");
    jw_string(&w, "ok");
    jw_element(&w);
    jw_key(&w, "uptime");
    jw_int(&w, (long long)(time(NULL) - s->started));
    jw_element(&w);
    jw_key(&w, "version");
    jw_string(&w, "0.1.0");
    if (s->metrics != NULL) {
        jw_element(&w);
        jw_key(&w, "metrics");
        jw_object_open(&w);
        s->metrics(&w, s->metrics_ctx);
        jw_element(&w);
        jw_key(&w, "hid");
        jw_object_open(&w);
        pthread_mutex_lock(&s->hid_stats_mu);
        jw_element(&w);
        jw_key(&w, "calls");
        jw_int(&w, (long long)s->hid_calls);
        jw_element(&w);
        jw_key(&w, "slow");
        jw_int(&w, (long long)s->hid_slow);
        jw_element(&w);
        jw_key(&w, "last_ms");
        jw_int(&w, (long long)s->hid_last_ms);
        jw_element(&w);
        jw_key(&w, "max_ms");
        jw_int(&w, (long long)s->hid_max_ms);
        pthread_mutex_unlock(&s->hid_stats_mu);
        jw_object_close(&w);
        jw_object_close(&w);
    }
    jw_object_close(&w);
    send_json(fd, 200, &w);
    jw_free(&w);
}

static void handle_codec(control_server *s, int fd) {
    json_writer w;
    jw_init(&w);
    jw_object_open(&w);
    jw_element(&w);
    jw_key(&w, "codec");
    jw_string(&w, "h264");
    jw_element(&w);
    jw_key(&w, "width");
    jw_int(&w, s->width);
    jw_element(&w);
    jw_key(&w, "height");
    jw_int(&w, s->height);
    jw_object_close(&w);
    send_json(fd, 200, &w);
    jw_free(&w);
}

/* stream_au starts at the next keyframe and then writes every access unit as
 * [4-byte big-endian length][Annex-B]. Recording clients reconnect after a
 * failure and get a fresh keyframe. */
static void handle_stream_au(control_server *s, int fd) {
    const char *header =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: application/octet-stream\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: close\r\n"
        "\r\n";
    if (write_all(fd, header, strlen(header)) != 0) {
        return;
    }
    pthread_mutex_lock(&s->au_mu);
    uint64_t cursor = s->au_seq;
    pthread_mutex_unlock(&s->au_mu);

    uint8_t *copy = NULL;
    size_t copy_cap = 0;
    int started = 0;
    while (!server_stopping(s)) {
        pthread_mutex_lock(&s->au_mu);
        if (s->au_seq == cursor) {
            struct timespec deadline;
            clock_gettime(CLOCK_REALTIME, &deadline);
            deadline.tv_sec += 1;
            pthread_cond_timedwait(&s->au_cv, &s->au_mu, &deadline);
        }
        if (s->au_seq == cursor) {
            pthread_mutex_unlock(&s->au_mu);
            continue;
        }
        /* A client that fell behind the ring skips ahead: recording keeps the
         * freshest units instead of growing memory without bound. */
        if (s->au_seq - cursor > CONTROL_AU_SLOTS) {
            cursor = s->au_seq - CONTROL_AU_SLOTS;
        }
        control_au *slot = &s->au[cursor % CONTROL_AU_SLOTS];
        int keyframe = slot->keyframe;
        size_t len = slot->len;
        if (len > copy_cap) {
            uint8_t *grown = realloc(copy, len);
            if (grown == NULL) {
                pthread_mutex_unlock(&s->au_mu);
                break;
            }
            copy = grown;
            copy_cap = len;
        }
        memcpy(copy, slot->data, len);
        cursor++;
        pthread_mutex_unlock(&s->au_mu);

        if (!started && !keyframe) {
            continue;
        }
        started = 1;
        uint8_t size[4] = {(uint8_t)(len >> 24), (uint8_t)(len >> 16), (uint8_t)(len >> 8),
                           (uint8_t)len};
        if (write_all(fd, size, sizeof(size)) != 0 || write_all(fd, copy, len) != 0) {
            break;
        }
    }
    free(copy);
}

void control_set_metrics(control_server *server, control_metrics_fn fn, void *ctx) {
    if (server == NULL) {
        return;
    }
    server->metrics = fn;
    server->metrics_ctx = ctx;
}

void control_set_video(control_server *server, int width, int height) {
    if (server == NULL) {
        return;
    }
    server->width = width;
    server->height = height;
}

void control_publish_au(control_server *server, const void *data, size_t len, int keyframe) {
    if (server == NULL || data == NULL || len == 0) {
        return;
    }
    pthread_mutex_lock(&server->au_mu);
    control_au *slot = &server->au[server->au_seq % CONTROL_AU_SLOTS];
    uint8_t *copy = realloc(slot->data, len);
    if (copy == NULL) {
        pthread_mutex_unlock(&server->au_mu);
        return;
    }
    slot->data = copy;
    memcpy(slot->data, data, len);
    slot->len = len;
    slot->keyframe = keyframe;
    server->au_seq++;
    pthread_cond_broadcast(&server->au_cv);
    pthread_mutex_unlock(&server->au_mu);
}


static axp_session *device_axp(control_server *s, char *err, size_t errlen) {
    if (s->axp != NULL) {
        return s->axp;
    }
    s->axp = axp_session_open(s->udid, err, errlen);
    return s->axp;
}

static process_session *device_proc(control_server *s, char *err, size_t errlen) {
    if (s->proc != NULL) {
        return s->proc;
    }
    s->proc = process_session_open(s->udid, err, errlen);
    return s->proc;
}

/* Drops the cached process session and opens a new one. The tunnel behind it
 * can die between calls (device replug, RSD reset), and the first symptom is
 * EPIPE from a plain request; a fresh handshake heals it. */
static process_session *device_proc_retry(control_server *s, char *err, size_t errlen) {
    if (s->proc != NULL) {
        process_session_close(s->proc);
        s->proc = NULL;
    }
    return device_proc(s, err, errlen);
}

static int url_decode(const char *src, char *out, size_t outlen) {
    size_t n = 0;
    for (size_t i = 0; src[i] != '\0'; i++) {
        char c = src[i];
        if (c == '%' && isxdigit((unsigned char)src[i + 1]) && isxdigit((unsigned char)src[i + 2])) {
            char hex[3] = {src[i + 1], src[i + 2], '\0'};
            c = (char)strtoul(hex, NULL, 16);
            i += 2;
        } else if (c == '+') {
            c = ' ';
        }
        if (n + 1 >= outlen) {
            return -1;
        }
        out[n++] = c;
    }
    out[n] = '\0';
    return 0;
}

static int query_param(const control_request *req, const char *name, char *out, size_t outlen) {
    if (req->query[0] == '\0') {
        return -1;
    }
    const char *p = req->query;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t len = amp ? (size_t)(amp - p) : strlen(p);
        const char *eq = memchr(p, '=', len);
        if (eq != NULL) {
            size_t key_len = (size_t)(eq - p);
            if (key_len == strlen(name) && memcmp(p, name, key_len) == 0) {
                char raw[512];
                size_t value_len = len - key_len - 1;
                if (value_len >= sizeof(raw)) {
                    return -1;
                }
                memcpy(raw, eq + 1, value_len);
                raw[value_len] = '\0';
                return url_decode(raw, out, outlen);
            }
        }
        if (amp == NULL) {
            break;
        }
        p = amp + 1;
    }
    return -1;
}

static void emit_tree_node(json_writer *w, const axp_tree *tree, const int *first_child,
                           const int *next_sibling, int index) {
    const axp_element *e = &tree->items[index];
    char handle[32];
    snprintf(handle, sizeof(handle), "e%d", index + 1);

    jw_object_open(w);
    jw_element(w);
    jw_key(w, "handle");
    jw_string(w, handle);
    jw_element(w);
    jw_key(w, "role");
    jw_string(w, e->role ? e->role : "");
    if (e->identifier != NULL && e->identifier[0] != '\0') {
        jw_element(w);
        jw_key(w, "id");
        jw_string(w, e->identifier);
    }
    if (e->label != NULL && e->label[0] != '\0') {
        jw_element(w);
        jw_key(w, "label");
        jw_string(w, e->label);
    }
    if (e->value != NULL && e->value[0] != '\0') {
        jw_element(w);
        jw_key(w, "value");
        jw_string(w, e->value);
    }
    jw_element(w);
    jw_key(w, "frame");
    jw_object_open(w);
    jw_element(w);
    jw_key(w, "x");
    jw_double(w, e->has_frame ? e->x : 0);
    jw_element(w);
    jw_key(w, "y");
    jw_double(w, e->has_frame ? e->y : 0);
    jw_element(w);
    jw_key(w, "width");
    jw_double(w, e->has_frame ? e->w : 0);
    jw_element(w);
    jw_key(w, "height");
    jw_double(w, e->has_frame ? e->h : 0);
    jw_object_close(w);
    jw_element(w);
    jw_key(w, "enabled");
    jw_bool(w, e->enabled != 0);
    if (first_child[index] >= 0) {
        jw_element(w);
        jw_key(w, "children");
        jw_array_open(w);
        for (int child = first_child[index]; child >= 0; child = next_sibling[child]) {
            jw_element(w);
            emit_tree_node(w, tree, first_child, next_sibling, child);
        }
        jw_array_close(w);
    }
    jw_object_close(w);
}

static void handle_tree(control_server *s, int fd) {
    char err[512] = {0};
    axp_tree tree = {0};
    pthread_mutex_lock(&s->ax_mu);
    pthread_mutex_lock(&s->mu);
    axp_session *axp = s->axp;
    pthread_mutex_unlock(&s->mu);
    if (axp == NULL) {
        /* Opening a DTX session can block for seconds when the device is
         * busy. Do it without mu: the control API must stay responsive. */
        axp = axp_session_open(s->udid, err, sizeof(err));
        if (axp != NULL) {
            pthread_mutex_lock(&s->mu);
            if (s->axp == NULL) {
                s->axp = axp;
            } else {
                axp_session_close(axp);
                axp = s->axp;
            }
            pthread_mutex_unlock(&s->mu);
        }
    }
    int rc = axp ? axp_session_walk(axp, 600, &tree, err, sizeof(err)) : -1;
    pthread_mutex_unlock(&s->ax_mu);
    if (rc != 0 || tree.count == 0) {
        axp_tree_free(&tree);
        send_error(fd, 503, err[0] ? err : "AXP walk returned no elements");
        return;
    }

    size_t n = tree.count;
    int *first_child = malloc(n * sizeof(*first_child));
    int *next_sibling = malloc(n * sizeof(*next_sibling));
    int *last_child = malloc(n * sizeof(*last_child));
    if (first_child == NULL || next_sibling == NULL || last_child == NULL) {
        free(first_child);
        free(next_sibling);
        free(last_child);
        axp_tree_free(&tree);
        send_error(fd, 500, "out of memory");
        return;
    }
    for (size_t i = 0; i < n; i++) {
        first_child[i] = -1;
        next_sibling[i] = -1;
        last_child[i] = -1;
    }
    for (size_t i = 1; i < n; i++) {
        int parent = tree.items[i].parent;
        if (parent >= 0 && (size_t)parent < i) {
            if (last_child[parent] < 0) {
                first_child[parent] = (int)i;
            } else {
                next_sibling[last_child[parent]] = (int)i;
            }
            last_child[parent] = (int)i;
        }
    }

    json_writer w;
    jw_init(&w);
    emit_tree_node(&w, &tree, first_child, next_sibling, 0);
    free(first_child);
    free(next_sibling);
    free(last_child);
    axp_tree_free(&tree);
    if (!w.ok) {
        jw_free(&w);
        send_error(fd, 500, "out of memory");
        return;
    }
    send_json(fd, 200, &w);
    jw_free(&w);
}

static int server_stopping(control_server *s) {
    pthread_mutex_lock(&s->mu);
    int stopping = s->stopping;
    pthread_mutex_unlock(&s->mu);
    return stopping;
}

static void handle_syslog(control_server *s, int fd) {
    char err[512] = {0};
    syslog_session *session = syslog_open(s->udid, err, sizeof(err));
    if (session == NULL) {
        send_error(fd, 503, err);
        return;
    }
    const char *header =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/plain; charset=utf-8\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: close\r\n"
        "\r\n";
    if (write_all(fd, header, strlen(header)) != 0) {
        syslog_close(session);
        return;
    }
    while (!server_stopping(s)) {
        char *line = NULL;
        int rc = syslog_next(session, &line, err, sizeof(err));
        if (rc == 1) {
            if (write_all(fd, line, strlen(line)) != 0 || write_all(fd, "\n", 1) != 0) {
                free(line);
                break;
            }
            free(line);
        } else if (rc < 0) {
            break;
        }
    }
    syslog_close(session);
}

static void handle_crash_list(control_server *s, int fd) {
    char err[512] = {0};
    char **names = NULL;
    size_t count = 0;
    if (crash_list(s->udid, &names, &count, err, sizeof(err)) != 0) {
        send_error(fd, 503, err);
        return;
    }
    json_writer w;
    jw_init(&w);
    jw_object_open(&w);
    jw_element(&w);
    jw_key(&w, "count");
    jw_int(&w, (long long)count);
    jw_element(&w);
    jw_key(&w, "reports");
    jw_array_open(&w);
    for (size_t i = 0; i < count; i++) {
        jw_element(&w);
        jw_string(&w, names[i]);
    }
    jw_array_close(&w);
    jw_object_close(&w);
    crash_free_names(names, count);
    send_json(fd, 200, &w);
    jw_free(&w);
}

static void handle_crash_report(control_server *s, int fd, const control_request *req) {
    char name[256];
    if (query_param(req, "name", name, sizeof(name)) != 0 || name[0] == '\0') {
        send_error(fd, 400, "name is required");
        return;
    }
    char err[512] = {0};
    char *data = NULL;
    size_t len = 0;
    if (crash_read(s->udid, name, &data, &len, err, sizeof(err)) != 0) {
        send_error(fd, 503, err);
        return;
    }
    char disposition[300];
    snprintf(disposition, sizeof(disposition), "attachment; filename=\"%s\"", name);
    char header[512];
    int n = snprintf(header, sizeof(header),
                     "HTTP/1.1 200 OK\r\n"
                     "Content-Type: application/octet-stream\r\n"
                     "Content-Disposition: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Cache-Control: no-store\r\n"
                     "Connection: close\r\n"
                     "\r\n",
                     disposition, len);
    if (n > 0 && write_all(fd, header, (size_t)n) == 0) {
        (void)write_all(fd, data, len);
    }
    free(data);
}

static int process_running(control_server *s, const char *bundle, char *err, size_t errlen) {
    const char *shortname = strrchr(bundle, '.');
    shortname = shortname ? shortname + 1 : bundle;
    char needle[256];
    snprintf(needle, sizeof(needle), "/%s.app/", shortname);

    pthread_mutex_lock(&s->mu);
    process_session *proc = device_proc(s, err, errlen);
    proc_entry *entries = NULL;
    size_t count = 0;
    int rc = proc ? process_session_list(proc, &entries, &count, err, errlen) : -1;
    if (rc != 0) {
        proc = device_proc_retry(s, err, errlen);
        rc = proc ? process_session_list(proc, &entries, &count, err, errlen) : -1;
    }
    pthread_mutex_unlock(&s->mu);
    if (rc != 0) {
        return -1;
    }
    int running = 0;
    for (size_t i = 0; i < count; i++) {
        if (entries[i].path != NULL && strstr(entries[i].path, needle) != NULL) {
            running = 1;
            break;
        }
        /* The device sometimes reports the process name without a bundle
         * path (the listprocesses reply keeps only the executable name). */
        if (entries[i].name != NULL && strcasecmp(entries[i].name, shortname) == 0) {
            running = 1;
            break;
        }
    }
    proc_entries_free(entries, count);
    return running;
}

static int bundle_body(const control_request *req, json_value **out, char *bundle, size_t bundlelen,
                       char *err, size_t errlen) {
    json_value *body = control_json_body(req, err, errlen);
    if (body == NULL) {
        return -1;
    }
    const char *value = json_string(json_get(body, "bundle"));
    if (value == NULL || value[0] == '\0' || strlen(value) >= bundlelen) {
        json_free(body);
        snprintf(err, errlen, "bundle is required");
        return -1;
    }
    strcpy(bundle, value);
    *out = body;
    return 0;
}

static void handle_app_launch(control_server *s, int fd, const control_request *req) {
    char err[512] = {0};
    json_value *body = NULL;
    char bundle[256];
    if (bundle_body(req, &body, bundle, sizeof(bundle), err, sizeof(err)) != 0) {
        send_error(fd, 400, err);
        return;
    }
    int terminate_existing = json_bool(json_get(body, "terminate_existing"), 0);
    pthread_mutex_lock(&s->mu);
    process_session *proc = device_proc(s, err, sizeof(err));
    int rc = proc ? process_session_launch(proc, bundle, terminate_existing, err, sizeof(err)) : -1;
    if (rc != 0) {
        proc = device_proc_retry(s, err, sizeof(err));
        rc = proc ? process_session_launch(proc, bundle, terminate_existing, err, sizeof(err)) : -1;
    }
    pthread_mutex_unlock(&s->mu);
    json_free(body);
    if (rc != 0) {
        send_error(fd, 503, err);
        return;
    }
    send_response(fd, 204, "application/json", "", 0);
}

static void handle_app_terminate(control_server *s, int fd, const control_request *req) {
    char err[512] = {0};
    json_value *body = NULL;
    char bundle[256];
    if (bundle_body(req, &body, bundle, sizeof(bundle), err, sizeof(err)) != 0) {
        send_error(fd, 400, err);
        return;
    }
    pthread_mutex_lock(&s->mu);
    process_session *proc = device_proc(s, err, sizeof(err));
    int rc = proc ? process_session_terminate(proc, bundle, err, sizeof(err)) : -1;
    if (rc != 0) {
        proc = device_proc_retry(s, err, sizeof(err));
        rc = proc ? process_session_terminate(proc, bundle, err, sizeof(err)) : -1;
    }
    pthread_mutex_unlock(&s->mu);
    json_free(body);
    if (rc != 0) {
        send_error(fd, 503, err);
        return;
    }
    send_response(fd, 204, "application/json", "", 0);
}

static void handle_app_uninstall(control_server *s, int fd, const control_request *req) {
    char err[512] = {0};
    json_value *body = NULL;
    char bundle[256];
    if (bundle_body(req, &body, bundle, sizeof(bundle), err, sizeof(err)) != 0) {
        send_error(fd, 400, err);
        return;
    }
    json_free(body);
    if (apps_uninstall(s->udid, bundle, err, sizeof(err)) != 0) {
        send_error(fd, 503, err);
        return;
    }
    send_response(fd, 204, "application/json", "", 0);
}

static void handle_app_state(control_server *s, int fd, const control_request *req) {
    char bundle[256];
    if (query_param(req, "bundle", bundle, sizeof(bundle)) != 0 || bundle[0] == '\0') {
        send_error(fd, 400, "bundle is required");
        return;
    }
    char err[512] = {0};
    int running = process_running(s, bundle, err, sizeof(err));
    if (running < 0) {
        send_error(fd, 503, err);
        return;
    }
    json_writer w;
    jw_init(&w);
    jw_object_open(&w);
    jw_element(&w);
    jw_key(&w, "state");
    jw_string(&w, running ? "running" : "not_running");
    jw_object_close(&w);
    send_json(fd, 200, &w);
    jw_free(&w);
}

/* Drops every cached device session. Installing a package re-registers the
 * app and can reset the device's services, leaving the old RSD handshakes
 * dead; the next request re-handshakes from scratch. */
static void reset_sessions(control_server *s) {
    if (s->hid != NULL) {
        hid_session_close(s->hid);
        s->hid = NULL;
    }
    if (s->shot != NULL) {
        screenshot_session_close(s->shot);
        s->shot = NULL;
    }
    if (s->axp != NULL) {
        axp_session_close(s->axp);
        s->axp = NULL;
    }
    if (s->proc != NULL) {
        process_session_close(s->proc);
        s->proc = NULL;
    }
}

static void dispatch(control_server *s, int fd, const control_request *req) {
    int is_get = strcmp(req->method, "GET") == 0;
    int is_post = strcmp(req->method, "POST") == 0;

    if (strcmp(req->path, "/reset") == 0) {
        if (is_post) {
            pthread_mutex_lock(&s->hid_mu);
            pthread_mutex_lock(&s->ax_mu);
            pthread_mutex_lock(&s->mu);
            reset_sessions(s);
            pthread_mutex_unlock(&s->mu);
            pthread_mutex_unlock(&s->ax_mu);
            pthread_mutex_unlock(&s->hid_mu);
            send_response(fd, 204, "application/json", "", 0);
        } else {
            send_error(fd, 405, "method not allowed");
        }
        return;
    }
    if (strcmp(req->path, "/health") == 0) {
        if (is_get) {
            handle_health(s, fd);
        } else {
            send_error(fd, 405, "method not allowed");
        }
        return;
    }
    if (strcmp(req->path, "/codec") == 0) {
        if (is_get) {
            handle_codec(s, fd);
        } else {
            send_error(fd, 405, "method not allowed");
        }
        return;
    }
    if (strcmp(req->path, "/stream.au") == 0) {
        if (is_get) {
            handle_stream_au(s, fd);
        } else {
            send_error(fd, 405, "method not allowed");
        }
        return;
    }
    if (strcmp(req->path, "/screenshot") == 0) {
        if (is_get) {
            handle_screenshot(s, fd);
        } else {
            send_error(fd, 405, "method not allowed");
        }
        return;
    }
    if (strcmp(req->path, "/apps") == 0) {
        if (is_get) {
            handle_apps(s, fd);
        } else {
            send_error(fd, 405, "method not allowed");
        }
        return;
    }
    if (strcmp(req->path, "/tree") == 0) {
        if (is_get) {
            handle_tree(s, fd);
        } else {
            send_error(fd, 405, "method not allowed");
        }
        return;
    }
    if (strcmp(req->path, "/syslog") == 0) {
        if (is_get) {
            handle_syslog(s, fd);
        } else {
            send_error(fd, 405, "method not allowed");
        }
        return;
    }
    if (strcmp(req->path, "/crash") == 0) {
        if (is_get) {
            handle_crash_list(s, fd);
        } else {
            send_error(fd, 405, "method not allowed");
        }
        return;
    }
    if (strcmp(req->path, "/crash/report") == 0) {
        if (is_get) {
            handle_crash_report(s, fd, req);
        } else {
            send_error(fd, 405, "method not allowed");
        }
        return;
    }
    if (strcmp(req->path, "/apps/state") == 0) {
        if (is_get) {
            handle_app_state(s, fd, req);
        } else {
            send_error(fd, 405, "method not allowed");
        }
        return;
    }
    if (strcmp(req->path, "/apps/launch") == 0) {
        if (is_post) {
            handle_app_launch(s, fd, req);
        } else {
            send_error(fd, 405, "method not allowed");
        }
        return;
    }
    if (strcmp(req->path, "/apps/terminate") == 0) {
        if (is_post) {
            handle_app_terminate(s, fd, req);
        } else {
            send_error(fd, 405, "method not allowed");
        }
        return;
    }
    if (strcmp(req->path, "/apps/uninstall") == 0) {
        if (is_post) {
            handle_app_uninstall(s, fd, req);
        } else {
            send_error(fd, 405, "method not allowed");
        }
        return;
    }
    if (strcmp(req->path, "/button") == 0) {
        if (is_post) {
            handle_button(s, fd, req);
        } else {
            send_error(fd, 405, "method not allowed");
        }
        return;
    }
    if (strcmp(req->path, "/touch") == 0) {
        if (is_post) {
            handle_touch(s, fd, req);
        } else {
            send_error(fd, 405, "method not allowed");
        }
        return;
    }
    if (strcmp(req->path, "/key") == 0) {
        if (is_post) {
            handle_key(s, fd, req);
        } else {
            send_error(fd, 405, "method not allowed");
        }
        return;
    }
    if (strcmp(req->path, "/text") == 0) {
        if (is_post) {
            handle_text(s, fd, req);
        } else {
            send_error(fd, 405, "method not allowed");
        }
        return;
    }
    send_error(fd, 404, "not found");
}

static int read_request(int fd, char **out, size_t *out_len) {
    size_t cap = 16384;
    char *buf = malloc(cap);
    if (buf == NULL) {
        return -1;
    }
    size_t used = 0;
    size_t header_end = 0;
    while (header_end == 0) {
        if (used + 1 > cap) {
            if (cap >= MAX_HEADER) {
                free(buf);
                return -2;
            }
            cap *= 2;
            char *grown = realloc(buf, cap);
            if (grown == NULL) {
                free(buf);
                return -1;
            }
            buf = grown;
        }
        ssize_t n = read(fd, buf + used, cap - used);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            free(buf);
            return -1;
        }
        used += (size_t)n;
        header_end = find_header_end(buf, used);
    }

    control_request tmp;
    char err[128] = {0};
    if (control_parse_request(buf, used, &tmp, err, sizeof(err)) != 0) {
        free(buf);
        return -3;
    }
    size_t content_length = tmp.content_length;
    if (content_length > MAX_BODY) {
        free(buf);
        return -2;
    }
    size_t total = header_end + content_length;
    if (total > cap) {
        char *grown = realloc(buf, total);
        if (grown == NULL) {
            free(buf);
            return -1;
        }
        buf = grown;
        cap = total;
    }
    while (used < total) {
        ssize_t n = read(fd, buf + used, cap - used);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) {
                continue;
            }
            free(buf);
            return -1;
        }
        used += (size_t)n;
    }
    *out = buf;
    *out_len = used;
    return 0;
}

static void *client_thread(void *arg) {
    client_arg *a = arg;
    control_server *s = a->server;
    int fd = a->fd;
    free(a);

    struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char *buf = NULL;
    size_t len = 0;
    int rc = read_request(fd, &buf, &len);
    if (rc == -2) {
        send_error(fd, 413, "request too large");
    } else if (rc == -3) {
        send_error(fd, 400, "bad request");
    } else if (rc == 0) {
        control_request req;
        char err[256] = {0};
        if (control_parse_request(buf, len, &req, err, sizeof(err)) != 0) {
            send_error(fd, 400, err);
        } else {
            dispatch(s, fd, &req);
        }
    }
    free(buf);
    close(fd);

    pthread_mutex_lock(&s->mu);
    s->refs--;
    pthread_cond_signal(&s->done);
    pthread_mutex_unlock(&s->mu);
    return NULL;
}

static void *accept_thread(void *arg) {
    control_server *s = arg;
    while (1) {
        struct pollfd p = {.fd = s->listen_fd, .events = POLLIN};
        int ready = poll(&p, 1, 200);
        if (ready < 0 && errno != EINTR) {
            break;
        }
        pthread_mutex_lock(&s->mu);
        int stopping = s->stopping;
        pthread_mutex_unlock(&s->mu);
        if (stopping) {
            break;
        }
        if (ready <= 0) {
            continue;
        }
        int fd = accept(s->listen_fd, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        pthread_mutex_lock(&s->mu);
        if (s->stopping) {
            pthread_mutex_unlock(&s->mu);
            close(fd);
            break;
        }
        s->refs++;
        pthread_mutex_unlock(&s->mu);

        client_arg *a = malloc(sizeof(*a));
        if (a == NULL) {
            close(fd);
            pthread_mutex_lock(&s->mu);
            s->refs--;
            pthread_cond_signal(&s->done);
            pthread_mutex_unlock(&s->mu);
            continue;
        }
        a->server = s;
        a->fd = fd;
        pthread_t t;
        if (pthread_create(&t, NULL, client_thread, a) != 0) {
            close(fd);
            free(a);
            pthread_mutex_lock(&s->mu);
            s->refs--;
            pthread_cond_signal(&s->done);
            pthread_mutex_unlock(&s->mu);
            continue;
        }
        pthread_detach(t);
    }
    return NULL;
}

static int parse_addr(const char *addr, char *host, size_t hostlen, char *port, size_t portlen) {
    const char *colon = strrchr(addr, ':');
    if (colon == NULL) {
        return -1;
    }
    size_t hlen = (size_t)(colon - addr);
    if (hlen >= hostlen) {
        return -1;
    }
    memcpy(host, addr, hlen);
    host[hlen] = '\0';
    if (strlen(colon + 1) >= portlen) {
        return -1;
    }
    strcpy(port, colon + 1);
    return 0;
}

/* Warm the HID service off the request path: the first tap otherwise pays for
 * the session handshake and the dtuhidd warmup gesture (~1 s). */
static void *hid_prewarm_thread(void *arg) {
    control_server *s = arg;
    char err[256] = {0};
    /* Hold hid_mu for the open (one tunnel, no competing open from /touch) but
     * not for the warm: a real touch can use the session immediately and pays
     * the 60 ms warm gesture at most. */
    pthread_mutex_lock(&s->hid_mu);
    hid_session *hid = hid_session_get(s, err, sizeof(err));
    pthread_mutex_unlock(&s->hid_mu);
    if (hid != NULL) {
        hid_session_warm(hid);
    }
    return NULL;
}

control_server *control_start(const char *udid, const char *addr, char *err, size_t errlen) {
    control_server *s = calloc(1, sizeof(*s));
    if (s == NULL) {
        snprintf(err, errlen, "out of memory");
        return NULL;
    }
    snprintf(s->udid, sizeof(s->udid), "%s", udid);
    s->listen_fd = -1;
    s->refs = 0;
    pthread_mutex_init(&s->mu, NULL);
    pthread_mutex_init(&s->ax_mu, NULL);
    pthread_mutex_init(&s->hid_mu, NULL);
    pthread_mutex_init(&s->hid_stats_mu, NULL);
    pthread_cond_init(&s->done, NULL);
    pthread_mutex_init(&s->au_mu, NULL);
    pthread_cond_init(&s->au_cv, NULL);
    s->started = time(NULL);

    char host[128], port[16];
    if (parse_addr(addr, host, sizeof(host), port, sizeof(port)) != 0) {
        snprintf(err, errlen, "bad address %s", addr);
        goto fail;
    }
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host[0] ? host : NULL, port, &hints, &res);
    if (gai != 0) {
        snprintf(err, errlen, "resolve %s: %s", addr, gai_strerror(gai));
        goto fail;
    }
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        snprintf(err, errlen, "socket: %s", strerror(errno));
        freeaddrinfo(res);
        goto fail;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(fd, res->ai_addr, res->ai_addrlen) != 0 || listen(fd, 16) != 0) {
        snprintf(err, errlen, "bind %s: %s", addr, strerror(errno));
        close(fd);
        freeaddrinfo(res);
        goto fail;
    }
    freeaddrinfo(res);
    s->listen_fd = fd;

    struct sockaddr_in bound;
    socklen_t bound_len = sizeof(bound);
    if (getsockname(fd, (struct sockaddr *)&bound, &bound_len) == 0) {
        s->port = ntohs(bound.sin_port);
    }
    if (pthread_create(&s->accept_thread, NULL, accept_thread, s) != 0) {
        snprintf(err, errlen, "cannot start the accept thread");
        close(fd);
        s->listen_fd = -1;
        goto fail;
    }
    pthread_t warm;
    if (pthread_create(&warm, NULL, hid_prewarm_thread, s) == 0) {
        pthread_detach(warm);
    }
    return s;

fail:
    pthread_mutex_destroy(&s->mu);
    pthread_cond_destroy(&s->done);
    free(s);
    return NULL;
}

int control_port(const control_server *s) { return s != NULL ? s->port : 0; }

void control_hid_stats(control_server *s, uint64_t *calls, time_t *last_at) {
    if (s == NULL) {
        return;
    }
    pthread_mutex_lock(&s->hid_stats_mu);
    if (calls != NULL) {
        *calls = s->hid_calls;
    }
    if (last_at != NULL) {
        *last_at = s->hid_last_at;
    }
    pthread_mutex_unlock(&s->hid_stats_mu);
}

void control_stop(control_server *s) {
    if (s == NULL) {
        return;
    }
    pthread_mutex_lock(&s->mu);
    s->stopping = 1;
    pthread_mutex_unlock(&s->mu);
    if (s->listen_fd >= 0) {
        shutdown(s->listen_fd, SHUT_RDWR);
    }
    pthread_join(s->accept_thread, NULL);
    if (s->listen_fd >= 0) {
        close(s->listen_fd);
        s->listen_fd = -1;
    }
    pthread_mutex_lock(&s->hid_mu);
    pthread_mutex_lock(&s->ax_mu);
    pthread_mutex_lock(&s->mu);
    while (s->refs > 0) {
        pthread_cond_wait(&s->done, &s->mu);
    }
    if (s->hid != NULL) {
        hid_session_close(s->hid);
        s->hid = NULL;
    }
    if (s->shot != NULL) {
        screenshot_session_close(s->shot);
        s->shot = NULL;
    }
    if (s->axp != NULL) {
        axp_session_close(s->axp);
        s->axp = NULL;
    }
    if (s->proc != NULL) {
        process_session_close(s->proc);
        s->proc = NULL;
    }
    pthread_mutex_unlock(&s->mu);
    pthread_mutex_unlock(&s->ax_mu);
    pthread_mutex_unlock(&s->hid_mu);
    pthread_mutex_destroy(&s->mu);
    pthread_mutex_destroy(&s->ax_mu);
    pthread_mutex_destroy(&s->hid_mu);
    pthread_mutex_destroy(&s->hid_stats_mu);
    pthread_cond_destroy(&s->done);
    free(s);
}
