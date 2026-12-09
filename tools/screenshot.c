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
#include <string.h>
#include <unistd.h>

#include "coredevice.h"
#include "tunnel.h"
#include "xpc_writer.h"

#define SCREEN_CAPTURE "com.apple.coredevice.screencaptureservice"
#define CAPTURE_FEATURE "com.apple.coredevice.feature.capturescreenshot"
#define CAPTURE_ACTION "com.apple.coredevice.action.capturescreenshot"

static void capture_input(xpc_writer *w) {
    xpc_dict_token input;
    xpcw_dict_open(w, 2, &input);
    xpcw_key(w, "displayUniqueID");
    xpcw_null(w);
    xpcw_key(w, "requestedFormat");
    xpcw_string(w, "png");
    xpcw_dict_close(w, input);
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

    xpc_message reply = {0};
    int rc = 1;
    if (coredevice_invoke(fd, CAPTURE_FEATURE, CAPTURE_ACTION, capture_input, &reply, err,
                          sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        close(fd);
        tunnel_close(&session);
        return 1;
    }

    const xpc_value *output = coredevice_output(&reply);
    const xpc_value *image = output ? xpc_dict_get(output, "image") : NULL;
    const char *error = coredevice_error(&reply);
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
        fprintf(stderr, "capture failed: %s\n", error);
    } else {
        fprintf(stderr, "capture failed: no image in the reply (%zu keys)\n",
                reply.body ? reply.body->pair_count : 0);
    }

    xpc_free_message(&reply);
    close(fd);
    tunnel_close(&session);
    return rc;
}
