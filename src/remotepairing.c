/*
 * c11-ios — src/remotepairing.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * The protocol is a small XPC conversation with remotepairingd:
 *   BrowseRequest -> device event with the per-device endpoint
 *   InitiatePairingCommand -> already-paired (1002) or a real error
 *   CreateAssertionCommand -> tunnelIPAddress + assertionIdentifier
 * The assertion and both connections must stay alive for the tunnel's life.
 */

#include "remotepairing.h"

#include <dispatch/dispatch.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xpc/xpc.h>

#define MACH_SERVICE "com.apple.CoreDevice.remotepairingd"
#define PAIRING_ALREADY_PAIRED 1002
#define BROWSE_TIMEOUT_SEC 10

struct remotepairing_tunnel {
    dispatch_queue_t queue;
    xpc_connection_t browse;
    xpc_connection_t device;
    xpc_object_t assertion_id;
    char udid[128];
    char ip[64];
};

static xpc_object_t command_message(const char *name) {
    xpc_object_t message = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(message, "mangledTypeName", name);
    xpc_object_t value = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_value(message, "value", value);
    xpc_release(value);
    return message;
}

static void device_info_from_event(xpc_object_t event, char *udid, size_t udid_len,
                                   xpc_object_t *endpoint) {
    xpc_object_t value = xpc_dictionary_get_value(event, "value");
    xpc_object_t found = value ? xpc_dictionary_get_value(value, "deviceFound") : NULL;
    xpc_object_t zero = found ? xpc_dictionary_get_value(found, "_0") : NULL;
    xpc_object_t info = zero ? xpc_dictionary_get_value(zero, "deviceInfo") : NULL;
    if (info == NULL) {
        return;
    }
    const char *name = xpc_dictionary_get_string(info, "udid");
    if (name != NULL) {
        snprintf(udid, udid_len, "%s", name);
    }
    *endpoint = xpc_dictionary_get_value(info, "endpoint");
}

remotepairing_tunnel *remotepairing_open(const char *udid, char *err, size_t errlen) {
    remotepairing_tunnel *t = calloc(1, sizeof(*t));
    if (t == NULL) {
        snprintf(err, errlen, "rp: out of memory");
        return NULL;
    }
    snprintf(t->udid, sizeof(t->udid), "%s", udid);
    t->queue = dispatch_queue_create("c11-ios.remotepairing", NULL);

    dispatch_semaphore_t ready = dispatch_semaphore_create(0);
    __block xpc_object_t found_endpoint = NULL;

    t->browse = xpc_connection_create_mach_service(MACH_SERVICE, t->queue, 0);
    xpc_connection_set_event_handler(t->browse, ^(xpc_object_t event) {
        if (xpc_get_type(event) == XPC_TYPE_ERROR) {
            if (event == XPC_ERROR_CONNECTION_INVALID) {
                dispatch_semaphore_signal(ready);
            }
            return;
        }
        char found_udid[128] = {0};
        xpc_object_t endpoint = NULL;
        device_info_from_event(event, found_udid, sizeof(found_udid), &endpoint);
        if (endpoint == NULL || found_endpoint != NULL || strcmp(found_udid, t->udid) != 0) {
            return;
        }
        xpc_retain(endpoint);
        found_endpoint = endpoint;
        dispatch_semaphore_signal(ready);
    });
    xpc_connection_activate(t->browse);

    xpc_object_t browse = command_message("RemotePairing.BrowseRequest");
    xpc_object_t value = xpc_dictionary_get_value(browse, "value");
    xpc_dictionary_set_bool(value, "currentDevicesOnly", false);
    /* Mercury needs a reply channel or drops the request silently. */
    xpc_connection_send_message_with_reply(t->browse, browse, t->queue, ^(xpc_object_t reply) {
        (void)reply;
    });
    xpc_release(browse);

    long waited = dispatch_semaphore_wait(
        ready, dispatch_time(DISPATCH_TIME_NOW, (int64_t)BROWSE_TIMEOUT_SEC * NSEC_PER_SEC));
    if (waited != 0 || found_endpoint == NULL) {
        snprintf(err, errlen, "rp: remotepairingd did not report device %s", udid);
        remotepairing_close(t);
        return NULL;
    }

    t->device = xpc_connection_create_from_endpoint(found_endpoint);
    xpc_release(found_endpoint);
    xpc_connection_set_event_handler(t->device, ^(xpc_object_t event) {
        (void)event;
    });
    xpc_connection_activate(t->device);

    xpc_object_t pairing = command_message("RemotePairing.InitiatePairingCommand");
    value = xpc_dictionary_get_value(pairing, "value");
    xpc_dictionary_set_bool(value, "requireNonInteractive", false);
    xpc_object_t reply = xpc_connection_send_message_with_reply_sync(t->device, pairing);
    xpc_release(pairing);
    if (reply == NULL) {
        snprintf(err, errlen, "rp: no pairing reply");
        remotepairing_close(t);
        return NULL;
    }
    xpc_object_t error = xpc_dictionary_get_value(reply, "error");
    if (error != NULL) {
        int64_t code = xpc_dictionary_get_int64(error, "code");
        if (code != PAIRING_ALREADY_PAIRED) {
            xpc_object_t info = xpc_dictionary_get_value(error, "userInfo");
            const char *text =
                info ? xpc_dictionary_get_string(info, "NSLocalizedDescription") : NULL;
            snprintf(err, errlen, "rp: pairing failed (code %lld): %s", (long long)code,
                     text ? text : "unknown error");
            xpc_release(reply);
            remotepairing_close(t);
            return NULL;
        }
    }
    xpc_release(reply);

    xpc_object_t assertion = command_message("RemotePairing.CreateAssertionCommand");
    value = xpc_dictionary_get_value(assertion, "value");
    xpc_dictionary_set_int64(value, "flags", 0);
    reply = xpc_connection_send_message_with_reply_sync(t->device, assertion);
    xpc_release(assertion);
    if (reply == NULL) {
        snprintf(err, errlen, "rp: no assertion reply");
        remotepairing_close(t);
        return NULL;
    }
    xpc_object_t response = xpc_dictionary_get_value(reply, "response");
    xpc_object_t id = response ? xpc_dictionary_get_value(response, "assertionIdentifier") : NULL;
    if (id != NULL) {
        xpc_retain(id);
        t->assertion_id = id;
    }
    xpc_object_t info = response ? xpc_dictionary_get_value(response, "info") : NULL;
    const char *ip = info ? xpc_dictionary_get_string(info, "tunnelIPAddress") : NULL;
    if (id == NULL || ip == NULL) {
        snprintf(err, errlen, "rp: the daemon did not create the tunnel");
        xpc_release(reply);
        remotepairing_close(t);
        return NULL;
    }
    snprintf(t->ip, sizeof(t->ip), "%s", ip);
    xpc_release(reply);
    return t;
}

const char *remotepairing_tunnel_ip(const remotepairing_tunnel *tunnel) {
    return tunnel ? tunnel->ip : NULL;
}

int remotepairing_find_ports(const char *tunnel_ip, int *ports, size_t max) {
    FILE *f = popen("/usr/bin/nettop -n -x -L 1 -m tcp -J interface,state 2>/dev/null", "r");
    if (f == NULL) {
        return -1;
    }
    char line[1024];
    int count = 0;
    while (count < (int)max && fgets(line, sizeof(line), f) != NULL) {
        if (strncmp(line, "tcp6 ", 5) != 0 || strstr(line, ",Established,") == NULL) {
            continue;
        }
        char *arrow = strstr(line, "<->");
        if (arrow == NULL) {
            continue;
        }
        char *foreign = arrow + 3;
        char *comma = strchr(foreign, ',');
        if (comma != NULL) {
            *comma = 0;
        }
        char *dot = strrchr(foreign, '.');
        if (dot == NULL) {
            continue;
        }
        *dot = 0;
        char *scope = strchr(foreign, '%');
        if (scope != NULL) {
            *scope = 0;
        }
        if (strcmp(foreign, tunnel_ip) != 0) {
            continue;
        }
        int port = atoi(dot + 1);
        if (port <= 0) {
            continue;
        }
        int duplicate = 0;
        for (int i = 0; i < count; i++) {
            if (ports[i] == port) {
                duplicate = 1;
            }
        }
        if (!duplicate) {
            ports[count++] = port;
        }
    }
    pclose(f);
    return count;
}

void remotepairing_close(remotepairing_tunnel *tunnel) {
    if (tunnel == NULL) {
        return;
    }
    if (tunnel->assertion_id != NULL) {
        xpc_release(tunnel->assertion_id);
    }
    if (tunnel->device != NULL) {
        xpc_connection_cancel(tunnel->device);
        xpc_release(tunnel->device);
    }
    if (tunnel->browse != NULL) {
        xpc_connection_cancel(tunnel->browse);
        xpc_release(tunnel->browse);
    }
    if (tunnel->queue != NULL) {
        dispatch_release(tunnel->queue);
    }
    free(tunnel);
}
