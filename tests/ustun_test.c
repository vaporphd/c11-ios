/*
 * c11-ios — tests/ustun_test.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * CoreDeviceProxy handshake parsing. The tunnel itself needs a device; the
 * JSON contract is checked here.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ustun.h"

static int failures;

static void check(int cond, const char *what) {
    if (!cond) {
        fprintf(stderr, "ustun_test: FAIL %s\n", what);
        failures++;
    }
}

static void test_valid(void) {
    const char *json =
        "{\"ServerAddress\":\"fd00:0:0:0:1:2:3:4\",\"ServerRSDPort\":58783,"
        "\"ClientParameters\":{\"Address\":\"fd00:0:0:0:5:6:7:8/64\",\"Netmask\":64,"
        "\"Mtu\":16000}}";
    ustun_handshake_reply reply;
    char err[128] = {0};
    check(ustun_parse_handshake(json, strlen(json), &reply, err, sizeof(err)) == 0, "parse reply");
    check(strcmp(reply.server, "fd00:0:0:0:1:2:3:4") == 0, "server address");
    check(strcmp(reply.client, "fd00:0:0:0:5:6:7:8/64") == 0, "client address kept verbatim");
    check(reply.mtu == 16000, "mtu");
}

/* The device's own reply, captured live: camelCase keys, compressed
 * addresses, netmask as text. */
static void test_device_shape(void) {
    const char *json =
        "{\"serverAddress\":\"fd71:366a:2499::1\",\"clientParameters\":{\"mtu\":1280,"
        "\"netmask\":\"ffff:ffff:ffff:ffff::\",\"address\":\"fd71:366a:2499::2\"},"
        "\"serverRSDPort\":57957,\"type\":\"serverHandshakeResponse\",\"flags\":1}";
    ustun_handshake_reply reply;
    char err[128] = {0};
    check(ustun_parse_handshake(json, strlen(json), &reply, err, sizeof(err)) == 0,
          "device reply parses");
    check(strcmp(reply.server, "fd71:366a:2499::1") == 0, "device server address");
    check(strcmp(reply.client, "fd71:366a:2499::2") == 0, "device client address");
    check(reply.mtu == 1280, "device mtu");
}

static void test_missing(void) {
    const char *no_server = "{\"ClientParameters\":{\"Address\":\"fd00::1\"}}";
    ustun_handshake_reply reply;
    char err[128] = {0};
    check(ustun_parse_handshake(no_server, strlen(no_server), &reply, err, sizeof(err)) == -1,
          "missing server rejected");

    const char *no_client = "{\"ServerAddress\":\"fd00::2\"}";
    check(ustun_parse_handshake(no_client, strlen(no_client), &reply, err, sizeof(err)) == -1,
          "missing client rejected");

    const char *broken = "{\"ServerAddress\":";
    check(ustun_parse_handshake(broken, strlen(broken), &reply, err, sizeof(err)) == -1,
          "broken json rejected");
    check(err[0] != '\0', "error message filled");

    check(ustun_parse_handshake(NULL, 0, &reply, err, sizeof(err)) == -1, "null json rejected");
}

static void test_defaults(void) {
    const char *json = "{\"ServerAddress\":\"fd00::2\",\"ClientParameters\":{\"Address\":\"fd00::1\"}}";
    ustun_handshake_reply reply;
    char err[128] = {0};
    check(ustun_parse_handshake(json, strlen(json), &reply, err, sizeof(err)) == 0, "parse minimal");
    check(reply.mtu == 1280, "handshake mtu default");
}

static void test_api_guards(void) {
    c11_ios_udp *sock = NULL;
    char err[64] = {0};
    check(ustun_udp_open(NULL, 0, &sock, err, sizeof(err)) == -1, "null tunnel rejected");
    check(ustun_udp_port(NULL) == 0, "null socket port");
    check(ustun_udp_drops(NULL) == 0, "null socket drops");
    check(ustun_client_addr(NULL) == NULL, "null tunnel address");
    ustun_udp_close(NULL);
    ustun_close(NULL);
}

int main(void) {
    test_valid();
    test_device_shape();
    test_missing();
    test_defaults();
    test_api_guards();
    if (failures != 0) {
        fprintf(stderr, "ustun_test: %d failure(s)\n", failures);
        return 1;
    }
    printf("ustun_test: ok\n");
    return 0;
}
