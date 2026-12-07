/*
 * c11-ios — src/service_stream.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * A byte stream to a lockdown StartService, with TLS handled inside. Used by
 * hosts that implement a protocol on top (CoreDeviceProxy packet tunnel).
 */

#ifndef C11_IOS_SERVICE_STREAM_H
#define C11_IOS_SERVICE_STREAM_H

#include <stddef.h>

typedef struct service_stream service_stream;

service_stream *service_stream_open(const char *udid, const char *service, char *err,
                                    size_t errlen);
/* Reads exactly len bytes. Returns 0 or -1. */
int service_stream_read(service_stream *stream, void *buf, size_t len, char *err, size_t errlen);
/* Writes all len bytes. Returns 0 or -1. */
int service_stream_write(service_stream *stream, const void *buf, size_t len, char *err,
                         size_t errlen);
/* Unblocks a pending read without releasing the TLS context. */
int service_stream_shutdown(service_stream *stream, char *err, size_t errlen);
void service_stream_close(service_stream *stream);

#endif /* C11_IOS_SERVICE_STREAM_H */
