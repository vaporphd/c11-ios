/*
 * c11-ios — src/ax.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * WDA-free accessibility tree: drive the accessibility inspector over DTX and
 * collect the focused elements with their Label/Value/Identifier attributes.
 */

#ifndef C11_IOS_AX_H
#define C11_IOS_AX_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    char *caption;
    char *label;
    char *value;
    char *identifier;
    uint8_t *platform_id;
    size_t platform_id_len;
} ax_element;

typedef struct {
    ax_element *items;
    size_t count;
} ax_tree;

/* Walks the focus until it revisits an element or max_elements is reached. */
int ax_walk(const char *udid, size_t max_elements, ax_tree *out, char *err, size_t errlen);

void ax_tree_free(ax_tree *tree);

#endif /* C11_IOS_AX_H */
