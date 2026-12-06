/*
 * c11-ios — tools/ax.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Walk the accessibility inspector focus over the DTX accessibility shim and
 * print the focused elements. This is the WDA-free path to the UI tree.
 *
 *   c11-ios-ax <udid> [moves]
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "bplist.h"
#include "dtx.h"
#include "tunnel.h"

#define AX_SHIM "com.apple.accessibility.axAuditDaemon.remoteserver.shim.remote"
#define FOCUS_EVENT "hostInspectorCurrentElementChanged:"

static void dump_value(const bpl_value *v, int depth) {
    switch (v->kind) {
    case BPL_STRING:
        printf("\"%s\"", v->string);
        break;
    case BPL_INT:
        printf("%lld", (long long)v->integer);
        break;
    case BPL_BOOL:
        printf("%s", v->boolean ? "true" : "false");
        break;
    case BPL_ARRAY:
        printf("[");
        for (size_t i = 0; i < v->item_count; i++) {
            if (i > 0) {
                printf(", ");
            }
            dump_value(v->items[i], depth + 1);
        }
        printf("]");
        break;
    case BPL_DICT:
        printf("{");
        for (size_t i = 0; i < v->pair_count; i++) {
            if (i > 0) {
                printf(", ");
            }
            printf("%s: ", v->keys[i]);
            dump_value(v->values[i], depth + 1);
        }
        printf("}");
        break;
    case BPL_DATA:
        printf("<%zu bytes>", v->data_len);
        break;
    default:
        printf("null");
        break;
    }
}

/* {"ObjectType":"passthrough","Value":X} wrappers carry the real value. */
static const bpl_value *unwrap(const bpl_value *v) {
    while (v != NULL && v->kind == BPL_DICT && v->pair_count == 2) {
        const bpl_value *type = bpl_dict_get(v, "ObjectType");
        const bpl_value *value = bpl_dict_get(v, "Value");
        if (type != NULL && type->kind == BPL_STRING && strcmp(type->string, "passthrough") == 0) {
            v = value;
        } else {
            break;
        }
    }
    return v;
}

static const bpl_value *find_value(const bpl_value *v, const char *key, int depth) {
    if (v == NULL || depth > 16) {
        return NULL;
    }
    v = unwrap(v);
    if (v->kind == BPL_DICT) {
        const bpl_value *direct = bpl_dict_get(v, key);
        if (direct != NULL) {
            return unwrap(direct);
        }
        for (size_t i = 0; i < v->pair_count; i++) {
            const bpl_value *found = find_value(v->values[i], key, depth + 1);
            if (found != NULL) {
                return found;
            }
        }
    } else if (v->kind == BPL_ARRAY) {
        for (size_t i = 0; i < v->item_count; i++) {
            const bpl_value *found = find_value(v->items[i], key, depth + 1);
            if (found != NULL) {
                return found;
            }
        }
    }
    return NULL;
}

static const char *find_string(const bpl_value *v, const char *key) {
    const bpl_value *found = find_value(v, key, 0);
    return found != NULL && found->kind == BPL_STRING ? found->string : NULL;
}

static void print_platform_id(const bpl_value *event) {
    const bpl_value *value = find_value(event, "PlatformElementValue_v1", 0);
    if (value == NULL || value->kind != BPL_DATA) {
        return;
    }
    printf(" platform=");
    for (size_t i = 0; i < value->data_len; i++) {
        printf("%02X", value->data[i]);
    }
}

static void archive_arg(bpl_obj *plain, dtx_arg *arg, uint8_t *buf, size_t cap) {
    bpl_arch *arch = bpl_arch_new();
    size_t n = arch ? bpl_arch_encode(arch, plain, buf, cap) : 0;
    bpl_arch_free(arch);
    arg->kind = DTX_ARG_BYTES;
    arg->bytes = buf;
    arg->bytes_len = n;
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    if (argc < 2) {
        fprintf(stderr, "usage: %s <udid> [moves]\n", argv[0]);
        return 2;
    }
    int moves = argc > 2 ? atoi(argv[2]) : 100;
    char err[512] = {0};
    tunnel_session session;
    if (tunnel_open(argv[1], &session, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    uint32_t port = rsd_service_port(&session.rsd, AX_SHIM);
    if (port == 0) {
        fprintf(stderr, "%s is not offered\n", AX_SHIM);
        tunnel_close(&session);
        return 1;
    }
    dtx_conn *dtx = dtx_connect(session.ip, (int)port, 1, err, sizeof(err));
    if (dtx == NULL) {
        fprintf(stderr, "%s\n", err);
        tunnel_close(&session);
        return 1;
    }

    uint8_t buf[8192];
    dtx_arg arg;
    bpl_obj *one = bpl_int(1);
    archive_arg(one, &arg, buf, sizeof(buf));
    bpl_free(one);
    if (dtx_send(dtx, 0, "deviceSetAppMonitoringEnabled:", &arg, 1, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        goto done;
    }
    bpl_obj *zero = bpl_int(0);
    archive_arg(zero, &arg, buf, sizeof(buf));
    bpl_free(zero);
    if (dtx_send(dtx, 0, "deviceInspectorSetMonitoredEventType:", &arg, 1, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        goto done;
    }

    char *visited[256] = {0};
    size_t visited_count = 0;
    for (int move = 0; move < moves; move++) {
        /* {"ObjectType":"passthrough","Value":{"allowNonAX":..,
         *  "direction":4,"includeContainers":1}} — the daemon's own wrapper. */
        char **opt_keys = calloc(3, sizeof(char *));
        bpl_obj **opt_vals = calloc(3, sizeof(bpl_obj *));
        char **allow_keys = calloc(1, sizeof(char *));
        bpl_obj **allow_vals = calloc(1, sizeof(bpl_obj *));
        char **dir_keys = calloc(1, sizeof(char *));
        bpl_obj **dir_vals = calloc(1, sizeof(bpl_obj *));
        char **inc_keys = calloc(1, sizeof(char *));
        bpl_obj **inc_vals = calloc(1, sizeof(bpl_obj *));
        char **outer_keys = calloc(2, sizeof(char *));
        bpl_obj **outer_vals = calloc(2, sizeof(bpl_obj *));

        allow_keys[0] = strdup("ObjectType");
        allow_vals[0] = bpl_string("passthrough");
        dir_keys[0] = strdup("ObjectType");
        dir_vals[0] = bpl_string("passthrough");
        inc_keys[0] = strdup("ObjectType");
        inc_vals[0] = bpl_string("passthrough");

        /* The inner option values are themselves passthrough wrappers. */
        char **iv_keys = calloc(2, sizeof(char *));
        bpl_obj **iv_vals = calloc(2, sizeof(bpl_obj *));
        iv_keys[0] = strdup("ObjectType");
        iv_vals[0] = bpl_string("passthrough");
        iv_keys[1] = strdup("Value");
        iv_vals[1] = bpl_int(4);
        opt_keys[0] = strdup("direction");
        opt_vals[0] = bpl_dict(iv_keys, iv_vals, 2);

        char **iv2_keys = calloc(2, sizeof(char *));
        bpl_obj **iv2_vals = calloc(2, sizeof(bpl_obj *));
        iv2_keys[0] = strdup("ObjectType");
        iv2_vals[0] = bpl_string("passthrough");
        iv2_keys[1] = strdup("Value");
        iv2_vals[1] = bpl_int(1);
        opt_keys[1] = strdup("includeContainers");
        opt_vals[1] = bpl_dict(iv2_keys, iv2_vals, 2);

        char **iv3_keys = calloc(2, sizeof(char *));
        bpl_obj **iv3_vals = calloc(2, sizeof(bpl_obj *));
        iv3_keys[0] = strdup("ObjectType");
        iv3_vals[0] = bpl_string("passthrough");
        iv3_keys[1] = strdup("Value");
        iv3_vals[1] = bpl_int(0);
        opt_keys[2] = strdup("allowNonAX");
        opt_vals[2] = bpl_dict(iv3_keys, iv3_vals, 2);

        outer_keys[0] = strdup("ObjectType");
        outer_vals[0] = bpl_string("passthrough");
        outer_keys[1] = strdup("Value");
        outer_vals[1] = bpl_dict(opt_keys, opt_vals, 3);

        bpl_obj *options = bpl_dict(outer_keys, outer_vals, 2);
        archive_arg(options, &arg, buf, sizeof(buf));
        if (getenv("C11_DUMP_AX")) {
            FILE *f = fopen(getenv("C11_DUMP_AX"), "wb");
            if (f != NULL) {
                fwrite(arg.bytes, 1, arg.bytes_len, f);
                fclose(f);
            }
        }
        bpl_free(options);
        if (dtx_send(dtx, 0, "deviceInspectorMoveWithOptions:", &arg, 1, err, sizeof(err)) != 0) {
            fprintf(stderr, "%s\n", err);
            break;
        }

        bpl_value *event = dtx_wait_event(dtx, FOCUS_EVENT, err, sizeof(err));
        if (event == NULL) {
            fprintf(stderr, "move %d: %s\n", move, err[0] ? err : "no focus event");
            break;
        }
        const char *caption = find_string(event, "CaptionTextValue_v1");
        if (caption == NULL || caption[0] == 0) {
            caption = find_string(event, "SpokenDescriptionValue_v1");
        }
        printf("element %d: %s", move, caption ? caption : "(no caption)");
        print_platform_id(event);
        printf("\n");
        const bpl_value *pid_value = find_value(event, "PlatformElementValue_v1", 0);
        if (pid_value != NULL && pid_value->kind == BPL_DATA) {
            char id[256] = {0};
            size_t limit = pid_value->data_len < 120 ? pid_value->data_len : 120;
            for (size_t i = 0; i < limit; i++) {
                snprintf(id + i * 2, sizeof(id) - i * 2, "%02X", pid_value->data[i]);
            }
            int seen = 0;
            for (size_t i = 0; i < visited_count; i++) {
                if (strcmp(visited[i], id) == 0) {
                    seen = 1;
                    break;
                }
            }
            if (seen) {
                printf("loop detected after %zu elements\n", visited_count);
                bpl_value_free(event);
                break;
            }
            if (visited_count < sizeof(visited) / sizeof(visited[0])) {
                visited[visited_count++] = strdup(id);
            }
        }
        if (getenv("C11_AX_VERBOSE")) {
            dump_value(event, 0);
            printf("\n");
        }
        bpl_value_free(event);
    }

done:
    for (size_t i = 0; i < visited_count; i++) {
        free(visited[i]);
    }
    dtx_close(dtx);
    tunnel_close(&session);
    return 0;
}
