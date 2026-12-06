/*
 * c11-ios — tools/launch.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Launch or terminate an application through com.apple.coredevice.appservice.
 * No WDA involved.
 *
 *   c11-ios-launch <udid> <bundle-id>          # launch (replacing a running copy)
 *   c11-ios-launch --terminate <udid> <bundle-id>
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "coredevice.h"
#include "tunnel.h"
#include "xpc_writer.h"

#define APP_SERVICE "com.apple.coredevice.appservice"
#define LAUNCH_FEATURE "com.apple.coredevice.feature.launchapplication"
#define LIST_PROCESSES "com.apple.coredevice.feature.listprocesses"
#define SIGNAL_FEATURE "com.apple.coredevice.feature.sendsignaltoprocess"

static const char *g_bundle_id = "";
static int g_terminate = 0;
static long long g_pid = -1;

static void launch_input(xpc_writer *w) {
    static const char empty_plist[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">"
        "<plist version=\"1.0\"><dict/></plist>";
    xpc_dict_token input;
    xpcw_dict_open(w, 3, &input);
    xpcw_key(w, "applicationSpecifier");
    {
        xpc_dict_token spec;
        xpcw_dict_open(w, 1, &spec);
        xpcw_key(w, "bundleIdentifier");
        {
            xpc_dict_token inner;
            xpcw_dict_open(w, 1, &inner);
            xpcw_key(w, "_0");
            xpcw_string(w, g_bundle_id);
            xpcw_dict_close(w, inner);
        }
        xpcw_dict_close(w, spec);
    }
    xpcw_key(w, "options");
    {
        xpc_dict_token options;
        xpcw_dict_open(w, 7, &options);
        xpcw_key(w, "arguments");
        {
            xpc_dict_token empty_args;
            xpcw_array_open(w, 0, &empty_args);
            xpcw_array_close(w, empty_args);
        }
        xpcw_key(w, "environmentVariables");
        xpcw_empty_dict(w);
        xpcw_key(w, "standardIOUsesPseudoterminals");
        xpcw_bool(w, 1);
        xpcw_key(w, "startStopped");
        xpcw_bool(w, 0);
        xpcw_key(w, "terminateExisting");
        xpcw_bool(w, 1);
        xpcw_key(w, "user");
        {
            xpc_dict_token user;
            xpcw_dict_open(w, 1, &user);
            xpcw_key(w, "shortName");
            xpcw_string(w, "mobile");
            xpcw_dict_close(w, user);
        }
        xpcw_key(w, "platformSpecificOptions");
        xpcw_data(w, empty_plist, sizeof(empty_plist) - 1);
        xpcw_dict_close(w, options);
    }
    xpcw_key(w, "standardIOIdentifiers");
    xpcw_empty_dict(w);
    xpcw_dict_close(w, input);
}

static void signal_input(xpc_writer *w) {
    xpc_dict_token input;
    xpcw_dict_open(w, 2, &input);
    xpcw_key(w, "process");
    {
        xpc_dict_token process;
        xpcw_dict_open(w, 1, &process);
        xpcw_key(w, "processIdentifier");
        xpcw_int64(w, g_pid);
        xpcw_dict_close(w, process);
    }
    xpcw_key(w, "signal");
    xpcw_int64(w, 9); /* SIGKILL */
    xpcw_dict_close(w, input);
}

/* Finds the pid of a running app by matching its executable path. */
static int find_pid(int fd, xpc_message *list, char *err, size_t errlen) {
    if (coredevice_invoke(fd, LIST_PROCESSES, NULL, NULL, list, err, errlen) != 0) {
        return -1;
    }
    const xpc_value *output = coredevice_output(list);
    const xpc_value *tokens = output ? xpc_dict_get(output, "processTokens") : NULL;
    if (tokens == NULL || tokens->kind != XPC_ARRAY) {
        snprintf(err, errlen, "process list has no tokens");
        return -1;
    }
    for (size_t i = 0; i < tokens->item_count; i++) {
        const xpc_value *token = tokens->items[i];
        const xpc_value *url = xpc_dict_get(token, "executableURL");
        const xpc_value *relative = url ? xpc_dict_get(url, "relative") : NULL;
        const char *path = relative ? xpc_as_string(relative) : NULL;
        const xpc_value *pid = xpc_dict_get(token, "processIdentifier");
        if (path == NULL || pid == NULL || pid->kind != XPC_INT64) {
            continue;
        }
        const char *short_name = strrchr(g_bundle_id, '.');
        short_name = short_name ? short_name + 1 : g_bundle_id;
        char bundle_dir[256];
        snprintf(bundle_dir, sizeof(bundle_dir), "/%s.app/", short_name);
        if (strstr(path, bundle_dir) != NULL) {
            g_pid = (long long)pid->integer;
            return 0;
        }
    }
    snprintf(err, errlen, "%s is not running", g_bundle_id);
    return -1;
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    int arg = 1;
    if (argc > 1 && strcmp(argv[1], "--terminate") == 0) {
        g_terminate = 1;
        arg = 2;
    }
    if (argc < arg + 2) {
        fprintf(stderr, "usage: %s [--terminate] <udid> <bundle-id>\n", argv[0]);
        return 2;
    }
    const char *udid = argv[arg];
    g_bundle_id = argv[arg + 1];

    char err[512] = {0};
    tunnel_session session;
    if (tunnel_open(udid, &session, err, sizeof(err)) != 0) {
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
    if (g_terminate) {
        xpc_message list;
        if (find_pid(fd, &list, err, sizeof(err)) != 0) {
            fprintf(stderr, "%s\n", err);
        } else {
            xpc_free_message(&list);
            if (coredevice_invoke(fd, SIGNAL_FEATURE, NULL, signal_input, &reply, err,
                                  sizeof(err)) != 0) {
                fprintf(stderr, "%s\n", err);
            } else if (coredevice_error(&reply) != NULL) {
                fprintf(stderr, "%s: %s\n", SIGNAL_FEATURE, coredevice_error(&reply));
            } else {
                printf("terminated %s pid=%lld\n", g_bundle_id, g_pid);
                rc = 0;
            }
            xpc_free_message(&reply);
        }
    } else if (coredevice_invoke(fd, LAUNCH_FEATURE, NULL, launch_input, &reply, err,
                                 sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
    } else if (coredevice_error(&reply) != NULL) {
        fprintf(stderr, "%s: %s\n", LAUNCH_FEATURE, coredevice_error(&reply));
    } else {
        const xpc_value *output = coredevice_output(&reply);
        const xpc_value *pid = output ? xpc_dict_get(output, "processIdentifier") : NULL;
        if (pid != NULL && pid->kind == XPC_INT64) {
            printf("launched %s pid=%lld\n", g_bundle_id, (long long)pid->integer);
        } else {
            printf("launched %s\n", g_bundle_id);
        }
        rc = 0;
        xpc_free_message(&reply);
    }
    close(fd);
    tunnel_close(&session);
    return rc;
}
