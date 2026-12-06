/*
 * c11-ios — tests/abi_test.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "c11_ios.h"

int main(void) {
    c11_ios *ios = c11_ios_create();
    assert(ios != NULL);
    assert(strcmp(c11_ios_version(), "0.1.0") == 0);
    assert(c11_ios_last_error(ios) != NULL);
    assert(c11_ios_list_devices(ios, NULL, NULL) == C11_IOS_ERR_INVALID);
    c11_ios_destroy(ios);
    puts("abi ok");
    return 0;
}
