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
    if (argc > 3 && strcmp(argv[1], "--install") == 0) {
        char ierr[512] = {0};
        if (apps_install(argv[2], argv[3], ierr, sizeof(ierr)) != 0) {
            fprintf(stderr, "install: %s\n", ierr);
            return 1;
        }
        printf("installed %s\n", argv[3]);
        return 0;
    }
    if (argc > 3 && strcmp(argv[1], "--uninstall") == 0) {
        char uerr[512] = {0};
        if (apps_uninstall(argv[2], argv[3], uerr, sizeof(uerr)) != 0) {
            fprintf(stderr, "uninstall: %s\n", uerr);
            return 1;
        }
        printf("uninstalled %s\n", argv[3]);
        return 0;
    }
    const char *udid = argc > 1 ? argv[1] : NULL;
    if (udid == NULL) {
        fprintf(stderr, "usage: %s <udid>\n       %s --uninstall <udid> <bundle-id>\n", argv[0], argv[0]);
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
