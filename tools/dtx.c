/*
 * c11-ios — tools/dtx.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Talk to the Instruments DTX hub: open the deviceinfo channel and invoke
 * runningProcesses. Proves the DTX transport without WDA.
 *
 *   c11-ios-dtx <udid>
 */

#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "dtx.h"
#include "tunnel.h"

#define HUB "com.apple.instruments.dtservicehub"
#define DEVICEINFO "com.apple.instruments.server.services.deviceinfo"

static void dump_value(const bpl_value *v, int depth) {
    for (int i = 0; i < depth; i++) {
        printf("  ");
    }
    switch (v->kind) {
    case BPL_STRING:
        printf("\"%s\"\n", v->string);
        break;
    case BPL_INT:
        printf("%lld\n", (long long)v->integer);
        break;
    case BPL_BOOL:
        printf("%s\n", v->boolean ? "true" : "false");
        break;
    case BPL_ARRAY:
        printf("[%zu]\n", v->item_count);
        for (size_t i = 0; i < v->item_count && i < 8; i++) {
            dump_value(v->items[i], depth + 1);
        }
        break;
    case BPL_DICT:
        printf("{%zu}\n", v->pair_count);
        for (size_t i = 0; i < v->pair_count && i < 12; i++) {
            for (int k = 0; k < depth + 1; k++) {
                printf("  ");
            }
            printf("%s: ", v->keys[i]);
            dump_value(v->values[i], depth + 1);
        }
        break;
    default:
        printf("(kind %d)\n", (int)v->kind);
        break;
    }
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    if (argc < 2) {
        fprintf(stderr, "usage: %s <udid> [service selector]\n", argv[0]);
        return 2;
    }
    char err[512] = {0};
    tunnel_session session;
    if (tunnel_open(argv[1], &session, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    const char *service = argc > 2 ? argv[2] : HUB;
    const char *selector = argc > 3 ? argv[3] : "runningProcesses";
    uint32_t port = rsd_service_port(&session.rsd, service);
    if (port == 0) {
        fprintf(stderr, "%s is not offered\n", service);
        tunnel_close(&session);
        return 1;
    }
    size_t service_len = strlen(service);
    int checkin = service_len >= 12 && strcmp(service + service_len - 12, ".shim.remote") == 0;
    dtx_conn *dtx = dtx_connect(session.ip, (int)port, checkin, err, sizeof(err));
    if (dtx == NULL) {
        fprintf(stderr, "%s\n", err);
        tunnel_close(&session);
        return 1;
    }
    int channel = 0;
    if (argc <= 2) {
        channel = dtx_open_channel(dtx, DEVICEINFO, err, sizeof(err));
        if (channel < 0) {
            fprintf(stderr, "%s\n", err);
            dtx_close(dtx);
            tunnel_close(&session);
            return 1;
        }
    }
    bpl_value *result = dtx_invoke(dtx, channel, selector, NULL, 0, err, sizeof(err));
    if (result == NULL) {
        fprintf(stderr, "%s\n", err);
        dtx_close(dtx);
        tunnel_close(&session);
        return 1;
    }
    dump_value(result, 0);
    bpl_value_free(result);
    dtx_close(dtx);
    tunnel_close(&session);
    return 0;
}
