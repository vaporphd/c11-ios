/*
 * c11-ios — src/service_stream.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include "service_stream.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "internal.h"

struct service_stream {
    void *tls;
    int fd;
};

service_stream *service_stream_open(const char *udid, const char *service, char *err,
                                    size_t errlen) {
    service_stream *stream = calloc(1, sizeof(*stream));
    if (stream == NULL) {
        snprintf(err, errlen, "out of memory");
        return NULL;
    }
    stream->fd = -1;
    if (service_open(udid, service, &stream->tls, &stream->fd, err, errlen) != 0) {
        free(stream);
        return NULL;
    }
    return stream;
}

int service_stream_read(service_stream *stream, void *buf, size_t len, char *err, size_t errlen) {
    if (stream == NULL) {
        snprintf(err, errlen, "service stream: no stream");
        return -1;
    }
    if (stream->tls != NULL) {
        return tls_raw_read_exact(stream->tls, buf, len, err, errlen);
    }
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(stream->fd, (char *)buf + off, len - off);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            snprintf(err, errlen, "service stream: read: %s", n < 0 ? strerror(errno) : "closed");
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

int service_stream_write(service_stream *stream, const void *buf, size_t len, char *err,
                         size_t errlen) {
    if (stream == NULL) {
        snprintf(err, errlen, "service stream: no stream");
        return -1;
    }
    if (stream->tls != NULL) {
        return tls_raw_write(stream->tls, buf, len, err, errlen);
    }
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(stream->fd, (const char *)buf + off, len - off);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n <= 0) {
            snprintf(err, errlen, "service stream: write: %s", n < 0 ? strerror(errno) : "closed");
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

int service_stream_shutdown(service_stream *stream, char *err, size_t errlen) {
    if (stream == NULL || stream->fd < 0) {
        snprintf(err, errlen, "service stream: no stream");
        return -1;
    }
    if (shutdown(stream->fd, SHUT_RDWR) != 0) {
        snprintf(err, errlen, "service stream: shutdown: %s", strerror(errno));
        return -1;
    }
    return 0;
}

void service_stream_close(service_stream *stream) {
    if (stream == NULL) {
        return;
    }
    if (stream->tls != NULL) {
        lockdown_tls_end(stream->tls);
    }
    if (stream->fd >= 0) {
        close(stream->fd);
    }
    free(stream);
}
