/*
 * c11-ios — tests/json_test.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/json.h"

static int failures;

#define CHECK(cond)                                                                \
    do {                                                                           \
        if (!(cond)) {                                                             \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                            \
        }                                                                          \
    } while (0)

static void test_parse(void) {
    const char *text = "{\"a\":1,\"b\":[\"x\",true,null,2.5],\"c\":{\"d\":\"e\\n\"},"
                       "\"u\":\"\\u0439\"}";
    char err[128] = {0};
    json_value *v = json_parse(text, strlen(text), err, sizeof(err));
    CHECK(v != NULL);
    if (v == NULL) {
        fprintf(stderr, "parse: %s\n", err);
        return;
    }
    int n = 0;
    CHECK(json_int(json_get(v, "a"), &n) == 0 && n == 1);
    const json_value *b = json_get(v, "b");
    CHECK(b != NULL && b->type == JSON_ARRAY && b->item_count == 4);
    CHECK(strcmp(json_string(b->items[0]), "x") == 0);
    CHECK(b->items[1]->type == JSON_BOOL && b->items[1]->boolean == 1);
    CHECK(b->items[2]->type == JSON_NULL);
    CHECK(b->items[3]->type == JSON_NUMBER && b->items[3]->number == 2.5);
    const json_value *c = json_get(v, "c");
    CHECK(c != NULL && strcmp(json_string(json_get(c, "d")), "e\n") == 0);
    CHECK(strcmp(json_string(json_get(v, "u")), "\xd0\xb9") == 0);
    json_free(v);
}

static void test_invalid(void) {
    const char *bad[] = {"{", "{\"a\":}", "[1", "tru", "{\"a\":1}x", "\"\\q\""};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        char err[128] = {0};
        json_value *v = json_parse(bad[i], strlen(bad[i]), err, sizeof(err));
        CHECK(v == NULL);
        CHECK(err[0] != '\0');
        json_free(v);
    }
}

static void test_escape(void) {
    char *escaped = json_escape("a\"b\\c\n\t");
    CHECK(escaped != NULL && strcmp(escaped, "a\\\"b\\\\c\\n\\t") == 0);
    free(escaped);

    json_writer w;
    jw_init(&w);
    jw_object_open(&w);
    jw_element(&w);
    jw_key(&w, "x");
    jw_int(&w, 7);
    jw_element(&w);
    jw_key(&w, "list");
    jw_array_open(&w);
    jw_element(&w);
    jw_bool(&w, 1);
    jw_element(&w);
    jw_null(&w);
    jw_array_close(&w);
    jw_object_close(&w);
    CHECK(w.ok);
    CHECK(strcmp(w.buf, "{\"x\":7,\"list\":[true,null]}") == 0);
    jw_free(&w);
}

int main(void) {
    test_parse();
    test_invalid();
    test_escape();
    if (failures == 0) {
        printf("json ok\n");
        return 0;
    }
    return 1;
}
