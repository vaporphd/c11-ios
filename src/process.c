/*
 * c11-ios — src/process.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Process control over CoreDevice's appservice. The session keeps the RSD
 * tunnel and the appservice connection open across calls.
 */

#include "process.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "coredevice.h"
#include "tunnel.h"
#include "xpc.h"
#include "xpc_writer.h"

#define APP_SERVICE "com.apple.coredevice.appservice"
#define LAUNCH_FEATURE "com.apple.coredevice.feature.launchapplication"
#define LIST_PROCESSES "com.apple.coredevice.feature.listprocesses"
#define SIGNAL_FEATURE "com.apple.coredevice.feature.sendsignaltoprocess"

struct process_session {
    tunnel_session tunnel;
    int fd;
};

typedef struct {
    const char *bundle_id;
    int terminate_existing;
    int64_t pid;
} input_ctx;

static const char *base_name(const char *path) {
    if (path == NULL) {
        return "?";
    }
    const char *slash = strrchr(path, '/');
    return slash != NULL ? slash + 1 : path;
}

static void launch_input(xpc_writer *w, void *opaque) {
    const input_ctx *ctx = opaque;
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
            xpcw_string(w, ctx->bundle_id);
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
        xpcw_bool(w, ctx->terminate_existing ? 1 : 0);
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

static void signal_input(xpc_writer *w, void *opaque) {
    const input_ctx *ctx = opaque;
    xpc_dict_token input;
    xpcw_dict_open(w, 2, &input);
    xpcw_key(w, "process");
    {
        xpc_dict_token process;
        xpcw_dict_open(w, 1, &process);
        xpcw_key(w, "processIdentifier");
        xpcw_int64(w, ctx->pid);
        xpcw_dict_close(w, process);
    }
    xpcw_key(w, "signal");
    xpcw_int64(w, 9); /* SIGKILL */
    xpcw_dict_close(w, input);
}

/* Parses one CoreDevice process list into entries. */
static int read_processes(const xpc_message *reply, proc_entry **out, size_t *count, char *err,
                          size_t errlen) {
    const xpc_value *output = coredevice_output(reply);
    const xpc_value *tokens = output ? xpc_dict_get(output, "processTokens") : NULL;
    const char *device_error = coredevice_error(reply);
    if (tokens == NULL || tokens->kind != XPC_ARRAY) {
        if (device_error != NULL) {
            snprintf(err, errlen, "process list failed: %s", device_error);
        } else {
            snprintf(err, errlen, "process list has no tokens");
        }
        return -1;
    }
    proc_entry *entries = calloc(tokens->item_count ? tokens->item_count : 1, sizeof(*entries));
    if (entries == NULL) {
        snprintf(err, errlen, "out of memory");
        return -1;
    }
    size_t used = 0;
    for (size_t i = 0; i < tokens->item_count; i++) {
        const xpc_value *token = tokens->items[i];
        const xpc_value *url = xpc_dict_get(token, "executableURL");
        const xpc_value *relative = url ? xpc_dict_get(url, "relative") : NULL;
        const char *path = relative ? xpc_as_string(relative) : NULL;
        const xpc_value *pid = xpc_dict_get(token, "processIdentifier");
        if (path == NULL || pid == NULL || pid->kind != XPC_INT64) {
            continue;
        }
        entries[used].pid = pid->integer;
        entries[used].path = strdup(path);
        entries[used].name = strdup(base_name(path));
        if (entries[used].path == NULL || entries[used].name == NULL) {
            proc_entries_free(entries, used + 1);
            snprintf(err, errlen, "out of memory");
            return -1;
        }
        used++;
    }
    *out = entries;
    *count = used;
    return 0;
}

process_session *process_session_open(const char *udid, char *err, size_t errlen) {
    process_session *session = calloc(1, sizeof(*session));
    if (session == NULL) {
        snprintf(err, errlen, "out of memory");
        return NULL;
    }
    session->fd = -1;
    if (tunnel_open(udid, &session->tunnel, err, errlen) != 0) {
        free(session);
        return NULL;
    }
    if (tunnel_service_connect(&session->tunnel, APP_SERVICE, &session->fd, err, errlen) != 0) {
        tunnel_close(&session->tunnel);
        free(session);
        return NULL;
    }
    return session;
}

void process_session_close(process_session *session) {
    if (session == NULL) {
        return;
    }
    if (session->fd >= 0) {
        close(session->fd);
    }
    tunnel_close(&session->tunnel);
    free(session);
}

int process_session_list(process_session *session, proc_entry **out, size_t *count, char *err,
                         size_t errlen) {
    *out = NULL;
    *count = 0;
    if (session == NULL || session->fd < 0) {
        snprintf(err, errlen, "process: no session");
        return -1;
    }
    xpc_message reply = {0};
    if (coredevice_invoke(session->fd, LIST_PROCESSES, NULL, NULL, &reply, err, errlen) != 0) {
        return -1;
    }
    int rc = read_processes(&reply, out, count, err, errlen);
    xpc_free_message(&reply);
    return rc;
}

int process_session_launch(process_session *session, const char *bundle_id, int terminate_existing,
                           char *err, size_t errlen) {
    if (session == NULL || session->fd < 0 || bundle_id == NULL) {
        snprintf(err, errlen, "process: no session");
        return -1;
    }
    input_ctx ctx = {.bundle_id = bundle_id, .terminate_existing = terminate_existing, .pid = 0};
    xpc_message reply = {0};
    if (coredevice_invoke_ctx(session->fd, LAUNCH_FEATURE, NULL, launch_input, &ctx, &reply, err,
                              errlen) != 0) {
        return -1;
    }
    const char *device_error = coredevice_error(&reply);
    int rc = 0;
    if (device_error != NULL) {
        snprintf(err, errlen, "launch %s: %s", bundle_id, device_error);
        rc = -1;
    }
    xpc_free_message(&reply);
    return rc;
}

/* Finds the pid of a running app by matching its executable path. */
static int find_pid(process_session *session, const char *bundle_id, int64_t *pid, char *err,
                    size_t errlen) {
    proc_entry *entries = NULL;
    size_t count = 0;
    if (process_session_list(session, &entries, &count, err, errlen) != 0) {
        return -1;
    }
    const char *short_name = strrchr(bundle_id, '.');
    short_name = short_name != NULL ? short_name + 1 : bundle_id;
    char bundle_dir[256];
    snprintf(bundle_dir, sizeof(bundle_dir), "/%s.app/", short_name);
    int found = 0;
    for (size_t i = 0; i < count; i++) {
        int hit = entries[i].path != NULL && strstr(entries[i].path, bundle_dir) != NULL;
        /* listprocesses does not always report a bundle path; the executable
         * name still identifies the app. */
        if (!hit && entries[i].name != NULL && strcasecmp(entries[i].name, short_name) == 0) {
            hit = 1;
        }
        if (hit) {
            *pid = entries[i].pid;
            found = 1;
            break;
        }
    }
    proc_entries_free(entries, count);
    return found ? 0 : 1;
}

int process_session_terminate(process_session *session, const char *bundle_id, char *err,
                              size_t errlen) {
    if (session == NULL || session->fd < 0 || bundle_id == NULL) {
        snprintf(err, errlen, "process: no session");
        return -1;
    }
    int64_t pid = 0;
    int found = find_pid(session, bundle_id, &pid, err, errlen);
    if (found < 0) {
        return -1;
    }
    if (found == 1) {
        return 0; /* not running */
    }
    input_ctx ctx = {.bundle_id = bundle_id, .terminate_existing = 0, .pid = pid};
    xpc_message reply = {0};
    if (coredevice_invoke_ctx(session->fd, SIGNAL_FEATURE, NULL, signal_input, &ctx, &reply, err,
                              errlen) != 0) {
        return -1;
    }
    const char *device_error = coredevice_error(&reply);
    int rc = 0;
    if (device_error != NULL) {
        snprintf(err, errlen, "terminate %s: %s", bundle_id, device_error);
        rc = -1;
    }
    xpc_free_message(&reply);
    return rc;
}

void proc_entries_free(proc_entry *entries, size_t count) {
    if (entries == NULL) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        free(entries[i].name);
        free(entries[i].path);
    }
    free(entries);
}
