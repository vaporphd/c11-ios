/*
 * c11-ios — tests/rsd_test.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "h2.h"
#include "rsd.h"
#include "xpc_encode.h"

#define CHECK(x)                                                                     \
    do {                                                                             \
        if (!(x)) {                                                                  \
            fprintf(stderr, "fail line %d: %s\n", __LINE__, #x);                    \
            return 1;                                                                \
        }                                                                            \
    } while (0)

static void *mock_rsd(void *arg) {
    int fd = *(int *)arg;
    uint8_t scratch[64];
    size_t want = 24 + 9; /* preface + SETTINGS header */
    size_t got = 0;
    while (got < want) {
        ssize_t n = read(fd, scratch + got, want - got);
        if (n <= 0) {
            return NULL;
        }
        got += (size_t)n;
    }

    entries props = {0}, nested = {0}, services = {0}, body = {0};
    w_key((writer *)&props, "UniqueDeviceID");
    e_string(&props, "UDID-FROM-RSD");
    w_key((writer *)&nested, "Port");
    e_string(&nested, "58783");
    w_key((writer *)&services, "com.apple.internal.devicecompute.CoreDeviceProxy");
    e_dict(&services, &nested, 1);
    w_key((writer *)&body, "MessageType");
    e_string(&body, "Handshake");
    w_key((writer *)&body, "Properties");
    e_dict(&body, &props, 1);
    w_key((writer *)&body, "Services");
    e_dict(&body, &services, 1);

    writer dict = {0}, msg = {0};
    w_dict(&dict, &body, 3);
    w_u32(&msg, XPC_WRAPPER_MAGIC);
    w_u32(&msg, 0);
    w_u64(&msg, 8 + dict.len);
    w_u64(&msg, 1);
    w_u32(&msg, XPC_OBJECT_MAGIC);
    w_u32(&msg, XPC_BODY_VERSION);
    memcpy(msg.buf + msg.len, dict.buf, dict.len);
    msg.len += dict.len;

    h2_write_frame(fd, H2_TYPE_SETTINGS, 0, 0, NULL, 0);
    /* Split the message across two DATA frames to exercise reassembly. */
    size_t half = msg.len / 2;
    h2_write_frame(fd, H2_TYPE_DATA, 0, 1, msg.buf, (uint32_t)half);
    h2_write_frame(fd, H2_TYPE_DATA, 0, 1, msg.buf + half, (uint32_t)(msg.len - half));
    return NULL;
}

int main(void) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(listener >= 0);
    int one = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    CHECK(bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    CHECK(listen(listener, 1) == 0);
    socklen_t len = sizeof(addr);
    CHECK(getsockname(listener, (struct sockaddr *)&addr, &len) == 0);

    int client = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(connect(client, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    int server_fd = accept(listener, NULL, NULL);
    CHECK(server_fd >= 0);
    pthread_t th;
    CHECK(pthread_create(&th, NULL, mock_rsd, &server_fd) == 0);

    rsd_handshake hs;
    char err[256] = {0};
    if (rsd_handshake_from_fd(client, &hs, err, sizeof(err)) != 0) {
        fprintf(stderr, "handshake: %s\n", err);
        return 1;
    }
    CHECK(strcmp(hs.udid, "UDID-FROM-RSD") == 0);
    CHECK(rsd_service_port(&hs, "com.apple.internal.devicecompute.CoreDeviceProxy") == 58783);
    CHECK(rsd_service_port(&hs, "absent.service") == 0);

    pthread_join(th, NULL);
    close(client);
    close(server_fd);
    close(listener);
    puts("rsd ok");
    return 0;
}
