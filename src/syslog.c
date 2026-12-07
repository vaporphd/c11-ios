/*
 * c11-ios — src/syslog.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * The relay sends NUL-terminated log lines. Non-ASCII bytes travel in the BSD
 * vis(3) encoding; decode it so C callers get UTF-8.
 */

#include "syslog.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "dtx.h"
#include "tunnel.h"

#define SYSLOG_SERVICE "com.apple.syslog_relay.shim.remote"
#define SYSLOG_READ_TIMEOUT 1 /* seconds */
#define SYSLOG_MAX_PENDING (256 * 1024)
#define SYSLOG_MAX_LINE (64 * 1024)

struct syslog_session {
    tunnel_session tunnel;
    int fd;
    char *pending;
    size_t pending_len;
    size_t pending_cap;
};

static int octal_digit(char c) { return c >= '0' && c <= '7'; }

static unsigned octal_value(char a, char b, char c) {
    return (unsigned)((a - '0') * 64 + (b - '0') * 8 + (c - '0'));
}

/* Reverses the vis(3) encoding the relay applies to high bytes. Only the
 * forms vis emits are interpreted; unknown escapes pass through unchanged. */
static char *decode_vis(const char *in, size_t len) {
    char *out = malloc(len + 1);
    if (out == NULL) {
        return NULL;
    }
    size_t used = 0;
    for (size_t i = 0; i < len; i++) {
        if (in[i] != '\\' || i + 1 >= len) {
            out[used++] = in[i];
            continue;
        }
        char next = in[i + 1];
        if (next == 'M' && i + 3 < len && in[i + 2] == '-' &&
            in[i + 3] >= 0x20 && in[i + 3] <= 0x7e) {
            out[used++] = (char)((unsigned char)in[i + 3] | 0x80);
            i += 3;
        } else if (next == 'M' && i + 3 < len && in[i + 2] == '^' &&
                   in[i + 3] >= 0x40 && in[i + 3] <= 0x7e) {
            out[used++] = (char)((((unsigned char)in[i + 3] ^ 0x40) | 0x80));
            i += 3;
        } else if (i + 3 < len && octal_digit(next) && octal_digit(in[i + 2]) &&
                   octal_digit(in[i + 3])) {
            unsigned value = octal_value(next, in[i + 2], in[i + 3]);
            if (value > 0 && value <= 0xff) {
                out[used++] = (char)value;
                i += 3;
            } else {
                out[used++] = in[i];
            }
        } else if (next == '\\') {
            out[used++] = '\\';
            i += 1;
        } else {
            out[used++] = in[i];
        }
    }
    while (used > 0 && (out[used - 1] == '\n' || out[used - 1] == '\r')) {
        used--;
    }
    out[used] = 0;
    return out;
}

/* Returns the next complete line, or NULL when the buffer has none. */
static char *take_line(syslog_session *session) {
    for (size_t i = 0; i < session->pending_len; i++) {
        if (session->pending[i] != 0) {
            continue;
        }
        size_t len = i > SYSLOG_MAX_LINE ? SYSLOG_MAX_LINE : i;
        char *line = decode_vis(session->pending, len);
        memmove(session->pending, session->pending + i + 1, session->pending_len - i - 1);
        session->pending_len -= i + 1;
        return line;
    }
    if (session->pending_len > SYSLOG_MAX_PENDING) {
        session->pending_len = 0; /* drop an oversized unterminated line */
    }
    return NULL;
}

syslog_session *syslog_open(const char *udid, char *err, size_t errlen) {
    syslog_session *session = calloc(1, sizeof(*session));
    if (session == NULL) {
        snprintf(err, errlen, "out of memory");
        return NULL;
    }
    session->fd = -1;
    if (tunnel_open(udid, &session->tunnel, err, errlen) != 0) {
        free(session);
        return NULL;
    }
    if (tunnel_service_connect_raw(&session->tunnel, SYSLOG_SERVICE, &session->fd, err, errlen) != 0) {
        tunnel_close(&session->tunnel);
        free(session);
        return NULL;
    }
    if (dtx_rsd_checkin(session->fd, err, errlen) != 0) {
        close(session->fd);
        tunnel_close(&session->tunnel);
        free(session);
        return NULL;
    }
    struct timeval tv = {.tv_sec = SYSLOG_READ_TIMEOUT, .tv_usec = 0};
    setsockopt(session->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return session;
}

int syslog_next(syslog_session *session, char **line, char *err, size_t errlen) {
    *line = NULL;
    if (session == NULL || session->fd < 0) {
        snprintf(err, errlen, "syslog: no session");
        return -1;
    }
    char *ready = take_line(session);
    if (ready != NULL) {
        *line = ready;
        return 1;
    }
    char chunk[4096];
    for (;;) {
        ssize_t n = recv(session->fd, chunk, sizeof(chunk), 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return 0; /* timeout: the caller checks its own context */
            }
            if (errno == EINTR) {
                continue;
            }
            snprintf(err, errlen, "syslog: read: %s", strerror(errno));
            return -1;
        }
        if (n == 0) {
            snprintf(err, errlen, "syslog: relay closed");
            return -1;
        }
        if (session->pending_len + (size_t)n > session->pending_cap) {
            size_t cap = session->pending_cap ? session->pending_cap * 2 : 8192;
            while (cap < session->pending_len + (size_t)n) {
                cap *= 2;
            }
            char *grown = realloc(session->pending, cap);
            if (grown == NULL) {
                snprintf(err, errlen, "out of memory");
                return -1;
            }
            session->pending = grown;
            session->pending_cap = cap;
        }
        memcpy(session->pending + session->pending_len, chunk, (size_t)n);
        session->pending_len += (size_t)n;
        ready = take_line(session);
        if (ready != NULL) {
            *line = ready;
            return 1;
        }
    }
}

void syslog_close(syslog_session *session) {
    if (session == NULL) {
        return;
    }
    if (session->fd >= 0) {
        close(session->fd);
    }
    tunnel_close(&session->tunnel);
    free(session->pending);
    free(session);
}
