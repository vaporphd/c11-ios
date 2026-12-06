/*
 * c11-ios — tests/h2_test.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "h2.h"

typedef struct {
    int fd;
} server_args;

static void *server(void *arg) {
    server_args *a = arg;
    uint8_t buf[64];
    /* Client preface (24 bytes) + empty SETTINGS header (9 bytes). */
    size_t want = 24 + 9;
    size_t got = 0;
    while (got < want) {
        ssize_t n = read(a->fd, buf + got, want - got);
        if (n <= 0) {
            return NULL;
        }
        got += (size_t)n;
    }
    h2_write_frame(a->fd, H2_TYPE_SETTINGS, 0, 0, NULL, 0);
    const uint8_t body[] = "hello-rsd";
    h2_write_frame(a->fd, H2_TYPE_DATA, 0, 1, body, sizeof(body) - 1);
    return NULL;
}

int main(void) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    int one = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    assert(bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    assert(listen(listener, 1) == 0);
    socklen_t len = sizeof(addr);
    assert(getsockname(listener, (struct sockaddr *)&addr, &len) == 0);

    int client = socket(AF_INET, SOCK_STREAM, 0);
    assert(connect(client, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    int server_fd = accept(listener, NULL, NULL);
    assert(server_fd >= 0);

    server_args args = {.fd = server_fd};
    pthread_t th;
    assert(pthread_create(&th, NULL, server, &args) == 0);

    assert(h2_send_preface(client) == 0);
    uint8_t buf[256];
    h2_frame frame;
    assert(h2_read_frame(client, buf, sizeof(buf), &frame) == 0);
    assert(frame.type == H2_TYPE_SETTINGS);
    assert(h2_read_frame(client, buf, sizeof(buf), &frame) == 0);
    assert(frame.type == H2_TYPE_DATA);
    assert(frame.stream_id == 1);
    assert(frame.length == 9 && memcmp(frame.payload, "hello-rsd", 9) == 0);

    pthread_join(th, NULL);
    close(client);
    close(server_fd);
    close(listener);
    puts("h2 ok");
    return 0;
}
