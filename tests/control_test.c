/*
 * c11-ios — tests/control_test.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <string.h>

#include "../src/control.h"

static int failures;

#define CHECK(cond)                                                                \
    do {                                                                           \
        if (!(cond)) {                                                             \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                            \
        }                                                                          \
    } while (0)

static void test_get(void) {
    const char *raw = "GET /health HTTP/1.1\r\nHost: x\r\n\r\n";
    control_request req;
    char err[128] = {0};
    CHECK(control_parse_request(raw, strlen(raw), &req, err, sizeof(err)) == 0);
    CHECK(strcmp(req.method, "GET") == 0);
    CHECK(strcmp(req.path, "/health") == 0);
    CHECK(req.keep_alive == 1);
    CHECK(req.body_len == 0);
    CHECK(req.content_length == 0);
    CHECK(req.incomplete == 0);
}

static void test_post_body(void) {
    const char *raw = "POST /text?trace=1 HTTP/1.1\r\n"
                      "Content-Length: 7\r\n"
                      "Connection: close\r\n"
                      "\r\n"
                      "{\"a\":1}";
    control_request req;
    char err[128] = {0};
    CHECK(control_parse_request(raw, strlen(raw), &req, err, sizeof(err)) == 0);
    CHECK(strcmp(req.method, "POST") == 0);
    CHECK(strcmp(req.path, "/text") == 0);
    CHECK(strcmp(req.query, "trace=1") == 0);
    CHECK(req.keep_alive == 0);
    CHECK(req.body_len == 7);
    CHECK(req.content_length == 7);
    CHECK(memcmp(req.body, "{\"a\":1}", 7) == 0);

    json_value *body = control_json_body(&req, err, sizeof(err));
    CHECK(body != NULL);
    json_free(body);
}

static void test_incomplete(void) {
    const char *raw = "POST /touch HTTP/1.1\r\nContent-Length: 10\r\n\r\n{}";
    control_request req;
    char err[128] = {0};
    CHECK(control_parse_request(raw, strlen(raw), &req, err, sizeof(err)) == 0);
    CHECK(req.content_length == 10);
    CHECK(req.body_len == 2);
    CHECK(req.incomplete == 1);
}

static void test_bad(void) {
    control_request req;
    char err[128] = {0};
    CHECK(control_parse_request("GET /", 5, &req, err, sizeof(err)) != 0);
    CHECK(control_parse_request("NONSENSE\r\n\r\n", 12, &req, err, sizeof(err)) != 0);
}

int main(void) {
    test_get();
    test_post_body();
    test_incomplete();
    test_bad();
    if (failures == 0) {
        printf("control ok\n");
        return 0;
    }
    return 1;
}
