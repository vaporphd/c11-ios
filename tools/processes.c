/*
 * c11-ios — tools/processes.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * List the device's processes through com.apple.coredevice.appservice.
 *
 *   c11-ios-processes <udid>
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "coredevice.h"
#include "tunnel.h"

#define APP_SERVICE "com.apple.coredevice.appservice"
#define LIST_PROCESSES "com.apple.coredevice.feature.listprocesses"

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    if (argc < 2) {
        fprintf(stderr, "usage: %s <udid>\n", argv[0]);
        return 2;
    }

    char err[512] = {0};
    tunnel_session session;
    if (tunnel_open(argv[1], &session, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    int fd = -1;
    if (tunnel_service_connect(&session, APP_SERVICE, &fd, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        tunnel_close(&session);
        return 1;
    }

    xpc_message reply;
    int rc = 1;
    if (coredevice_invoke(fd, LIST_PROCESSES, NULL, NULL, &reply, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        close(fd);
        tunnel_close(&session);
        return 1;
    }

    const xpc_value *output = coredevice_output(&reply);
    const xpc_value *tokens = output ? xpc_dict_get(output, "processTokens") : NULL;
    const char *error = coredevice_error(&reply);
    if (tokens != NULL && tokens->kind == XPC_ARRAY) {
        printf("%zu processes\n", tokens->item_count);
        for (size_t i = 0; i < tokens->item_count; i++) {
            const xpc_value *token = tokens->items[i];
            const xpc_value *url = xpc_dict_get(token, "executableURL");
            const xpc_value *relative = url ? xpc_dict_get(url, "relative") : NULL;
            const char *path = relative ? xpc_as_string(relative) : NULL;
            const xpc_value *pid = xpc_dict_get(token, "processIdentifier");
            const char *name = path ? strrchr(path, '/') : NULL;
            name = name ? name + 1 : (path ? path : "?");
            long long pid_value = pid && pid->kind == XPC_INT64 ? (long long)pid->integer : -1;
            printf("%-8lld %s\n", pid_value, name);
        }
        rc = 0;
    } else if (error != NULL) {
        fprintf(stderr, "list failed: %s\n", error);
    } else {
        fprintf(stderr, "list failed: no processTokens (%zu keys)\n",
                reply.body ? reply.body->pair_count : 0);
    }

    xpc_free_message(&reply);
    close(fd);
    tunnel_close(&session);
    return rc;
}
