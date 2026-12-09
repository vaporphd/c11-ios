/*
 * c11-ios — src/coredevice.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include "coredevice.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CORE_DEVICE_DDI_PROTOCOL 2
#define CORE_DEVICE_VERSION "629.3"

void coredevice_uuid(char out[37]) {
    unsigned char b[16];
    FILE *f = fopen("/dev/urandom", "rb");
    if (f == NULL || fread(b, 1, sizeof(b), f) != sizeof(b)) {
        unsigned seed = (unsigned)time(NULL) ^ (unsigned)getpid();
        for (size_t i = 0; i < sizeof(b); i++) {
            seed = seed * 1103515245u + 12345u;
            b[i] = (unsigned char)(seed >> 16);
        }
    }
    if (f != NULL) {
        fclose(f);
    }
    b[6] = (unsigned char)((b[6] & 0x0f) | 0x40);
    b[8] = (unsigned char)((b[8] & 0x3f) | 0x80);
    snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12],
             b[13], b[14], b[15]);
}

static void write_version(xpc_writer *w) {
    xpcw_key(w, "CoreDevice.coreDeviceVersion");
    xpc_dict_token version;
    xpcw_dict_open(w, 3, &version);
    xpcw_key(w, "components");
    {
        xpc_dict_token components;
        xpcw_array_open(w, 2, &components);
        xpcw_uint64(w, 629);
        xpcw_uint64(w, 3);
        xpcw_array_close(w, components);
    }
    xpcw_key(w, "originalComponentsCount");
    xpcw_int64(w, 2);
    xpcw_key(w, "stringValue");
    xpcw_string(w, CORE_DEVICE_VERSION);
    xpcw_dict_close(w, version);
}

static int invoke_common(int fd, const char *feature, const char *action,
                         coredevice_input_ctx_fn input, void *ctx, xpc_message *reply, char *err,
                         size_t errlen) {
    if (reply != NULL) {
        reply->body = NULL;
    }
    char device_id[37], invocation_id[37];
    coredevice_uuid(device_id);
    coredevice_uuid(invocation_id);

    uint8_t body[16384];
    xpc_writer w;
    xpcw_init(&w, body, sizeof(body));
    xpcw_payload_header(&w);
    xpc_dict_token root;
    xpcw_dict_open(&w, action ? 8 : 7, &root);
    xpcw_key(&w, "CoreDevice.CoreDeviceDDIProtocolVersion");
    xpcw_int64(&w, CORE_DEVICE_DDI_PROTOCOL);
    write_version(&w);
    xpcw_key(&w, "CoreDevice.deviceIdentifier");
    xpcw_string(&w, device_id);
    xpcw_key(&w, "CoreDevice.invocationIdentifier");
    xpcw_string(&w, invocation_id);
    xpcw_key(&w, "CoreDevice.featureIdentifier");
    xpcw_string(&w, feature);
    if (action != NULL) {
        xpcw_key(&w, "CoreDevice.actionIdentifier");
        xpcw_string(&w, action);
    }
    xpcw_key(&w, "CoreDevice.action");
    xpcw_empty_dict(&w);
    xpcw_key(&w, "CoreDevice.input");
    if (input != NULL) {
        input(&w, ctx);
    } else {
        xpcw_empty_dict(&w);
    }
    xpcw_dict_close(&w, root);
    if (!w.ok) {
        snprintf(err, errlen, "coredevice: request too large");
        return -1;
    }

    uint8_t frame[17000];
    size_t frame_len = xpcw_wrap(frame, sizeof(frame),
                                 XPC_FLAG_ALWAYS_SET | XPC_FLAG_DATA_PRESENT | XPC_FLAG_WANTING_REPLY,
                                 1, body, w.len);
    if (frame_len == 0) {
        snprintf(err, errlen, "coredevice: frame too large");
        return -1;
    }
    return rsd_request(fd, frame, frame_len, reply, err, errlen);
}

static void plain_input(xpc_writer *w, void *ctx) {
    ((coredevice_input_fn)ctx)(w);
}

int coredevice_invoke(int fd, const char *feature, const char *action,
                      coredevice_input_fn input, xpc_message *reply, char *err, size_t errlen) {
    return invoke_common(fd, feature, action, input ? plain_input : NULL, (void *)input, reply, err,
                         errlen);
}

int coredevice_invoke_ctx(int fd, const char *feature, const char *action,
                          coredevice_input_ctx_fn input, void *ctx, xpc_message *reply, char *err,
                          size_t errlen) {
    return invoke_common(fd, feature, action, input, ctx, reply, err, errlen);
}

const xpc_value *coredevice_output(const xpc_message *reply) {
    return reply->body ? xpc_dict_get(reply->body, "CoreDevice.output") : NULL;
}

const char *coredevice_error(const xpc_message *reply) {
    if (reply->body == NULL) {
        return NULL;
    }
    const xpc_value *error = xpc_dict_get(reply->body, "CoreDevice.error");
    if (error == NULL) {
        return NULL;
    }
    const xpc_value *user_info = xpc_dict_get(error, "userInfo");
    const xpc_value *detail = user_info ? xpc_dict_get(user_info, "NSLocalizedDescription") : NULL;
    return detail ? xpc_as_string(detail) : "unknown CoreDevice error";
}
