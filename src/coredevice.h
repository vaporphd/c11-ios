/*
 * c11-ios — src/coredevice.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * The CoreDevice feature envelope used by the DDI services (screen capture,
 * app service, device control). One request is a dictionary of feature and
 * action identifiers plus the feature input.
 */

#ifndef C11_IOS_COREDEVICE_H
#define C11_IOS_COREDEVICE_H

#include <stddef.h>
#include <stdint.h>

#include "rsd.h"
#include "xpc_writer.h"

/* Builds the CoreDevice.input dictionary; may be NULL for an empty input. */
typedef void (*coredevice_input_fn)(xpc_writer *w);
/* Same with a caller context, for inputs that need values. */
typedef void (*coredevice_input_ctx_fn)(xpc_writer *w, void *ctx);

/* Sends one feature invocation on an open service connection and returns the
 * output value of the reply (owned by reply). */
int coredevice_invoke(int fd, const char *feature, const char *action,
                      coredevice_input_fn input, xpc_message *reply, char *err, size_t errlen);
int coredevice_invoke_ctx(int fd, const char *feature, const char *action,
                          coredevice_input_ctx_fn input, void *ctx, xpc_message *reply, char *err,
                          size_t errlen);

/* The reply's CoreDevice.output, or NULL. */
const xpc_value *coredevice_output(const xpc_message *reply);

/* A readable error from CoreDevice.error, or NULL. */
const char *coredevice_error(const xpc_message *reply);

/* A random UUID string for the envelope identifiers. */
void coredevice_uuid(char out[37]);

#endif /* C11_IOS_COREDEVICE_H */
