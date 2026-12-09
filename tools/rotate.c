/*
 * c11-ios — tools/rotate.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Rotate the device 90 degrees over the CoreDevice devicecontrol service,
 * reached through the native RSD tunnel. A small end-to-end proof of the
 * service layer: tunnel -> RSD handshake -> service connection -> XPC request.
 *
 *   c11-ios-rotate <udid> [left|right]
 */

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "remotepairing.h"
#include "rsd.h"
#include "xpc_writer.h"

#define DEVICECONTROL "com.apple.coredevice.devicecontrol"
#define ORIENTATION_FEATURE "com.apple.coredevice.feature.remote.devicecontrol.orientation"

static int connect_host(const char *host, int port) {
    struct sockaddr_in6 sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin6_family = AF_INET6;
    sa.sin6_port = htons((uint16_t)port);
    if (inet_pton(AF_INET6, host, &sa.sin6_addr) != 1) {
        return -1;
    }
    int fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Finds the first port that answers the RSD handshake, and returns it with the
 * device UDID. The tunnel's RSD port is remoted's connection, not a fixed one. */
static int discover_rsd(const char *ip, const uint8_t uuid[16], rsd_handshake *hs, char *err,
                        size_t errlen) {
    int ports[16];
    int count = remotepairing_find_ports(ip, ports, 16);
    for (int i = 0; i < count; i++) {
        int fd = connect_host(ip, ports[i]);
        if (fd < 0) {
            continue;
        }
        int rc = rsd_handshake_from_fd_uuid(fd, uuid, hs, err, errlen);
        close(fd);
        if (rc == 0) {
            return 0;
        }
    }
    snprintf(err, errlen, "no RSD port answered on %s", ip);
    return -1;
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    if (argc < 2) {
        fprintf(stderr, "usage: %s <udid> [left|right]\n", argv[0]);
        return 2;
    }
    const char *direction = argc > 2 ? argv[2] : "left";

    char err[512] = {0};
    uint8_t uuid[16];
    if (rsd_remoted_uuid(uuid) != 0 && rsd_default_uuid(uuid) != 0) {
        fprintf(stderr, "cannot derive a handshake uuid\n");
        return 1;
    }

    remotepairing_tunnel *tunnel = remotepairing_open(argv[1], err, sizeof(err));
    if (tunnel == NULL) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    const char *ip = remotepairing_tunnel_ip(tunnel);

    rsd_handshake hs;
    if (discover_rsd(ip, uuid, &hs, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        remotepairing_close(tunnel);
        return 1;
    }
    uint32_t port = rsd_service_port(&hs, DEVICECONTROL);
    if (port == 0) {
        fprintf(stderr, "%s is not offered by the device\n", DEVICECONTROL);
        remotepairing_close(tunnel);
        return 1;
    }

    int fd = connect_host(ip, (int)port);
    if (fd < 0) {
        fprintf(stderr, "connect service: %s\n", strerror(errno));
        remotepairing_close(tunnel);
        return 1;
    }
    if (rsd_connection_open(fd, uuid, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        close(fd);
        remotepairing_close(tunnel);
        return 1;
    }

    uint8_t body[1024];
    xpc_writer w;
    xpcw_init(&w, body, sizeof(body));
    xpcw_payload_header(&w);
    xpc_dict_token root;
    xpcw_dict_open(&w, 3, &root);
    xpcw_key(&w, "featureIdentifier");
    xpcw_string(&w, ORIENTATION_FEATURE);
    xpcw_key(&w, "messageType");
    xpcw_string(&w, "OrientationRequest");
    xpcw_key(&w, "payload");
    {
        xpc_dict_token payload;
        xpcw_dict_open(&w, 1, &payload);
        xpcw_key(&w, "rotate");
        {
            xpc_dict_token rotate;
            xpcw_dict_open(&w, 1, &rotate);
            xpcw_key(&w, "_0");
            xpcw_string(&w, direction);
            xpcw_dict_close(&w, rotate);
        }
        xpcw_dict_close(&w, payload);
    }
    xpcw_dict_close(&w, root);
    if (!w.ok) {
        fprintf(stderr, "request too large\n");
        close(fd);
        remotepairing_close(tunnel);
        return 1;
    }

    xpc_message reply = {0};
    uint8_t frame[2048];
    size_t frame_len = xpcw_wrap(frame, sizeof(frame),
                                 XPC_FLAG_ALWAYS_SET | XPC_FLAG_DATA_PRESENT | XPC_FLAG_WANTING_REPLY,
                                 1, body, w.len);
    if (frame_len == 0 || rsd_request(fd, frame, frame_len, &reply, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        close(fd);
        remotepairing_close(tunnel);
        return 1;
    }

    const xpc_value *orientation = xpc_dict_get(reply.body, "currentDeviceOrientation");
    const xpc_value *locked = xpc_dict_get(reply.body, "currentDeviceOrientationLocked");
    if (orientation != NULL && xpc_as_string(orientation) != NULL) {
        printf("orientation=%s", xpc_as_string(orientation));
        if (locked != NULL && locked->kind == XPC_BOOL) {
            printf(" locked=%s", locked->boolean ? "yes" : "no");
        }
        printf("\n");
    } else {
        printf("reply keys=%zu (no orientation field)\n", reply.body->pair_count);
    }

    xpc_free_message(&reply);
    close(fd);
    remotepairing_close(tunnel);
    return orientation != NULL ? 0 : 1;
}
