/*
 * c11-ios — tools/screenshot.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Capture the device screen through com.apple.coredevice.screencaptureservice
 * over the native RSD tunnel. Writes a PNG file.
 *
 *   c11-ios-screenshot <udid> <out.png>
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "tunnel.h"
#include "xpc_writer.h"

#define SCREEN_CAPTURE "com.apple.coredevice.screencaptureservice"
#define CAPTURE_FEATURE "com.apple.coredevice.feature.capturescreenshot"
#define CAPTURE_ACTION "com.apple.coredevice.action.capturescreenshot"

static void make_uuid(char out[37]) {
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
    xpcw_string(w, "629.3");
    xpcw_dict_close(w, version);
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    if (argc < 3) {
        fprintf(stderr, "usage: %s <udid> <out.png>\n", argv[0]);
        return 2;
    }

    char err[512] = {0};
    tunnel_session session;
    if (tunnel_open(argv[1], &session, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    int fd = -1;
    if (tunnel_service_connect(&session, SCREEN_CAPTURE, &fd, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        tunnel_close(&session);
        return 1;
    }

    char device_id[37], invocation_id[37];
    make_uuid(device_id);
    make_uuid(invocation_id);

    uint8_t body[4096];
    xpc_writer w;
    xpcw_init(&w, body, sizeof(body));
    xpcw_payload_header(&w);
    xpc_dict_token root;
    xpcw_dict_open(&w, 8, &root);
    xpcw_key(&w, "CoreDevice.CoreDeviceDDIProtocolVersion");
    xpcw_int64(&w, 2);
    write_version(&w);
    xpcw_key(&w, "CoreDevice.deviceIdentifier");
    xpcw_string(&w, device_id);
    xpcw_key(&w, "CoreDevice.invocationIdentifier");
    xpcw_string(&w, invocation_id);
    xpcw_key(&w, "CoreDevice.featureIdentifier");
    xpcw_string(&w, CAPTURE_FEATURE);
    xpcw_key(&w, "CoreDevice.actionIdentifier");
    xpcw_string(&w, CAPTURE_ACTION);
    xpcw_key(&w, "CoreDevice.action");
    xpcw_empty_dict(&w);
    xpcw_key(&w, "CoreDevice.input");
    {
        xpc_dict_token input;
        xpcw_dict_open(&w, 2, &input);
        xpcw_key(&w, "displayUniqueID");
        xpcw_null(&w);
        xpcw_key(&w, "requestedFormat");
        xpcw_string(&w, "png");
        xpcw_dict_close(&w, input);
    }
    xpcw_dict_close(&w, root);

    uint8_t frame[8192];
    size_t frame_len = xpcw_wrap(frame, sizeof(frame),
                                 XPC_FLAG_ALWAYS_SET | XPC_FLAG_DATA_PRESENT | XPC_FLAG_WANTING_REPLY,
                                 1, body, w.len);
    if (getenv("C11_DUMP_BODY")) {
        FILE *d = fopen(getenv("C11_DUMP_BODY"), "wb");
        if (d) {
            fwrite(frame, 1, frame_len, d);
            fclose(d);
        }
    }
    xpc_message reply;
    if (!w.ok || frame_len == 0 || rsd_request(fd, frame, frame_len, &reply, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        close(fd);
        tunnel_close(&session);
        return 1;
    }

    int rc = 1;
    const xpc_value *output = xpc_dict_get(reply.body, "CoreDevice.output");
    const xpc_value *image = output ? xpc_dict_get(output, "image") : NULL;
    const xpc_value *error = xpc_dict_get(reply.body, "CoreDevice.error");
    if (image != NULL && image->kind == XPC_DATA) {
        FILE *f = fopen(argv[2], "wb");
        if (f == NULL) {
            perror("open output");
        } else {
            if (fwrite(image->data, 1, image->data_len, f) == image->data_len) {
                printf("captured %zu bytes to %s\n", image->data_len, argv[2]);
                rc = 0;
            }
            fclose(f);
        }
    } else if (error != NULL) {
        const xpc_value *user_info = xpc_dict_get(error, "userInfo");
        const xpc_value *detail = user_info ? xpc_dict_get(user_info, "NSLocalizedDescription") : NULL;
        fprintf(stderr, "capture failed: %s\n", detail ? xpc_as_string(detail) : "unknown error");
    } else {
        fprintf(stderr, "capture failed: no image in the reply (%zu keys)\n", reply.body->pair_count);
    }

    xpc_free_message(&reply);
    close(fd);
    tunnel_close(&session);
    return rc;
}
