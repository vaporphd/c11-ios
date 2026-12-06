/*
 * c11-ios — tools/ax.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Print the WDA-free accessibility tree.
 *
 *   c11-ios-ax <udid> [max-elements] [--json]
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ax.h"

static void json_string(const char *s) {
    putchar('"');
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        switch (*p) {
        case '"':
            printf("\\\"");
            break;
        case '\\':
            printf("\\\\");
            break;
        case '\n':
            printf("\\n");
            break;
        case '\r':
            printf("\\r");
            break;
        case '\t':
            printf("\\t");
            break;
        default:
            if (*p < 0x20) {
                printf("\\u%04x", *p);
            } else {
                putchar(*p);
            }
        }
    }
    putchar('"');
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    if (argc < 2) {
        fprintf(stderr, "usage: %s <udid> [max-elements] [--json]\n", argv[0]);
        return 2;
    }
    size_t max_elements = 100;
    int json = 0;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            json = 1;
        } else {
            max_elements = (size_t)strtoul(argv[i], NULL, 10);
            if (max_elements == 0) {
                max_elements = 100;
            }
        }
    }

    char err[512] = {0};
    ax_tree tree;
    if (ax_walk(argv[1], max_elements, &tree, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    for (size_t i = 0; i < tree.count; i++) {
        const ax_element *e = &tree.items[i];
        if (json) {
            printf("{\"index\":%zu,\"caption\":", i);
            json_string(e->caption);
            printf(",\"platform_identifier\":\"");
            for (size_t b = 0; b < e->platform_id_len; b++) {
                printf("%02X", e->platform_id[b]);
            }
            printf("\",\"label\":");
            json_string(e->label);
            printf(",\"value\":");
            json_string(e->value);
            printf(",\"identifier\":");
            json_string(e->identifier);
            printf("}\n");
        } else {
            printf("element %zu: %s", i, e->caption ? e->caption : "(no caption)");
            printf(" platform=");
            for (size_t b = 0; b < e->platform_id_len; b++) {
                printf("%02X", e->platform_id[b]);
            }
            if (e->label && e->label[0]) {
                printf(" Label=%s", e->label);
            }
            if (e->value && e->value[0]) {
                printf(" Value=%s", e->value);
            }
            if (e->identifier && e->identifier[0]) {
                printf(" Identifier=%s", e->identifier);
            }
            printf("\n");
        }
    }
    ax_tree_free(&tree);
    return tree.count > 0 ? 0 : 1;
}
