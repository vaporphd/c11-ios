/*
 * c11-ios — src/screenshot.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include "screenshot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "coredevice.h"
#include "tunnel.h"
#include "xpc_writer.h"

#define SCREEN_CAPTURE "com.apple.coredevice.screencaptureservice"
#define CAPTURE_FEATURE "com.apple.coredevice.feature.capturescreenshot"
#define CAPTURE_ACTION "com.apple.coredevice.action.capturescreenshot"

struct screenshot_session {
    tunnel_session tunnel;
    int fd;
};

static void capture_input(xpc_writer *w) {
    xpc_dict_token input;
    xpcw_dict_open(w, 2, &input);
    xpcw_key(w, "displayUniqueID");
    xpcw_null(w);
    xpcw_key(w, "requestedFormat");
    xpcw_string(w, "png");
    xpcw_dict_close(w, input);
}

screenshot_session *screenshot_session_open(const char *udid, char *err, size_t errlen) {
    screenshot_session *session = calloc(1, sizeof(*session));
    if (session == NULL) {
        snprintf(err, errlen, "out of memory");
        return NULL;
    }
    session->fd = -1;
    if (tunnel_open(udid, &session->tunnel, err, errlen) != 0) {
        free(session);
        return NULL;
    }
    if (tunnel_service_connect(&session->tunnel, SCREEN_CAPTURE, &session->fd, err, errlen) != 0) {
        tunnel_close(&session->tunnel);
        free(session);
        return NULL;
    }
    return session;
}

int screenshot_session_capture(screenshot_session *session, char **png, size_t *len, char *err,
                               size_t errlen) {
    *png = NULL;
    *len = 0;
    if (session == NULL || session->fd < 0) {
        snprintf(err, errlen, "screenshot: no session");
        return -1;
    }
    xpc_message reply = {0};
    if (coredevice_invoke(session->fd, CAPTURE_FEATURE, CAPTURE_ACTION, capture_input, &reply, err,
                          errlen) != 0) {
        return -1;
    }
    const xpc_value *output = coredevice_output(&reply);
    const xpc_value *image = output ? xpc_dict_get(output, "image") : NULL;
    const char *device_error = coredevice_error(&reply);
    int rc = -1;
    if (image != NULL && image->kind == XPC_DATA && image->data_len > 0) {
        char *copy = malloc(image->data_len);
        if (copy == NULL) {
            snprintf(err, errlen, "out of memory");
        } else {
            memcpy(copy, image->data, image->data_len);
            *png = copy;
            *len = image->data_len;
            rc = 0;
        }
    } else if (device_error != NULL) {
        snprintf(err, errlen, "capture failed: %s", device_error);
    } else {
        snprintf(err, errlen, "capture failed: no image in the reply");
    }
    xpc_free_message(&reply);
    return rc;
}

void screenshot_session_close(screenshot_session *session) {
    if (session == NULL) {
        return;
    }
    if (session->fd >= 0) {
        close(session->fd);
    }
    tunnel_close(&session->tunnel);
    free(session);
}
