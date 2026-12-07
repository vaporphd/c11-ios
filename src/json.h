/*
 * c11-ios — src/json.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Small JSON value parser and a growable writer for control responses.
 */

#ifndef C11_IOS_JSON_H
#define C11_IOS_JSON_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
    JSON_NULL,
    JSON_BOOL,
    JSON_NUMBER,
    JSON_STRING,
    JSON_ARRAY,
    JSON_OBJECT,
} json_type;

typedef struct json_value json_value;

struct json_value {
    json_type type;
    int boolean;
    double number;
    char *string;
    json_value **items;
    size_t item_count;
    char **keys;
    json_value **values;
    size_t value_count;
};

/* Parses one JSON value. Returns NULL and fills err on malformed input. */
json_value *json_parse(const char *data, size_t len, char *err, size_t errlen);
void json_free(json_value *value);

const json_value *json_get(const json_value *object, const char *key);
const char *json_string(const json_value *value);
int json_bool(const json_value *value, int fallback);

/* Copies a number into out; fails for non-numbers or fractional values. */
int json_int(const json_value *value, int *out);

/* Growable output buffer. */
typedef struct {
    char *buf;
    size_t len;
    size_t cap;
    int ok;
} json_writer;

void jw_init(json_writer *w);
void jw_free(json_writer *w);
void jw_raw(json_writer *w, const char *s);
void jw_string(json_writer *w, const char *s);
void jw_int(json_writer *w, long long v);
void jw_double(json_writer *w, double v);
void jw_bool(json_writer *w, int v);
void jw_null(json_writer *w);
void jw_key(json_writer *w, const char *key);
void jw_object_open(json_writer *w);
void jw_object_close(json_writer *w);
void jw_array_open(json_writer *w);
void jw_array_close(json_writer *w);
/* Appends a separator before every element after the first. */
void jw_element(json_writer *w);
/* Escapes a string; returns a malloc'd buffer or NULL on a bad byte. */
char *json_escape(const char *s);

#endif /* C11_IOS_JSON_H */
