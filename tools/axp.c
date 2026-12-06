/*
 * c11-ios — tools/axp.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Print the AXP accessibility tree with frames.
 *
 *   c11-ios-axp <udid> [max-elements] [--json]
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "axp.h"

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
    size_t max_elements = 120;
    int json = 0;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            json = 1;
        } else {
            max_elements = (size_t)strtoul(argv[i], NULL, 10);
            if (max_elements == 0) {
                max_elements = 120;
            }
        }
    }

    char err[512] = {0};
    axp_tree tree;
    if (axp_walk(argv[1], max_elements, &tree, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s\n", err);
        return 1;
    }
    for (size_t i = 0; i < tree.count; i++) {
        const axp_element *e = &tree.items[i];
        if (json) {
            printf("{\"index\":%zu,\"parent\":%d,\"depth\":%d,\"role\":", i, e->parent,
                   e->depth);
            json_string(e->role);
            printf(",\"label\":");
            json_string(e->label);
            printf(",\"value\":");
            json_string(e->value);
            printf(",\"identifier\":");
            json_string(e->identifier);
            printf(",\"enabled\":%s,\"frame\":{\"x\":%.2f,\"y\":%.2f,\"width\":%.2f,"
                   "\"height\":%.2f},\"children\":%d}\n",
                   e->enabled ? "true" : "false", e->x, e->y, e->w, e->h, e->children);
        } else {
            printf("%*s[%zu] %s", e->depth * 2, "", i, e->role ? e->role : "(no role)");
            if (e->label && e->label[0]) {
                printf(" label=%s", e->label);
            }
            if (e->value && e->value[0]) {
                printf(" value=%s", e->value);
            }
            if (e->identifier && e->identifier[0]) {
                printf(" id=%s", e->identifier);
            }
            if (e->has_frame) {
                printf(" frame={{%.1f, %.1f}, {%.1f, %.1f}}", e->x, e->y, e->w, e->h);
            }
            putchar('\n');
        }
    }
    fprintf(stderr, "%zu elements\n", tree.count);
    axp_tree_free(&tree);
    return 0;
}
