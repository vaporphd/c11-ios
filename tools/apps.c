/*
 * c11-ios — tools/apps.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "apps.h"

int main(int argc, char **argv) {
    const char *udid = argc > 1 ? argv[1] : NULL;
    if (udid == NULL) {
        fprintf(stderr, "usage: %s <udid>\n", argv[0]);
        return 2;
    }
    app_entry *apps = NULL;
    size_t count = 0;
    char err[512] = {0};
    if (apps_list(udid, &apps, &count, err, sizeof(err)) != 0) {
        fprintf(stderr, "apps: %s\n", err);
        return 1;
    }
    printf("%zu apps\n", count);
    for (size_t i = 0; i < count; i++) {
        printf("%s\t%s\t%s\n", apps[i].bundle_id ? apps[i].bundle_id : "?",
               apps[i].name ? apps[i].name : "?",
               apps[i].version ? apps[i].version : "?");
    }
    apps_free(apps, count);
    return 0;
}
