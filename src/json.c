/*
 * c11-ios — src/json.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include "json.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define JSON_MAX_DEPTH 32

typedef struct {
    const char *p;
    const char *end;
    char *err;
    size_t errlen;
} parser;

static json_value *parse_value(parser *ps, int depth);

static void fail(parser *ps, const char *message) {
    if (ps->err != NULL && ps->err[0] == '\0') {
        snprintf(ps->err, ps->errlen, "%s", message);
    }
}

static void skip_space(parser *ps) {
    while (ps->p < ps->end &&
           (*ps->p == ' ' || *ps->p == '\t' || *ps->p == '\n' || *ps->p == '\r')) {
        ps->p++;
    }
}

static json_value *new_value(parser *ps, json_type type) {
    json_value *v = calloc(1, sizeof(*v));
    if (v == NULL) {
        fail(ps, "out of memory");
        return NULL;
    }
    v->type = type;
    return v;
}

static int hex4(parser *ps, unsigned *out) {
    if (ps->end - ps->p < 4) {
        fail(ps, "short \\u escape");
        return -1;
    }
    unsigned value = 0;
    for (int i = 0; i < 4; i++) {
        char c = ps->p[i];
        value <<= 4;
        if (c >= '0' && c <= '9') {
            value |= (unsigned)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            value |= (unsigned)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            value |= (unsigned)(c - 'A' + 10);
        } else {
            fail(ps, "invalid \\u escape");
            return -1;
        }
    }
    ps->p += 4;
    *out = value;
    return 0;
}

static size_t utf8_put(char *dst, unsigned cp) {
    if (cp < 0x80) {
        dst[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        dst[0] = (char)(0xC0 | (cp >> 6));
        dst[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        dst[0] = (char)(0xE0 | (cp >> 12));
        dst[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        dst[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    dst[0] = (char)(0xF0 | (cp >> 18));
    dst[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    dst[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    dst[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static char *parse_string_raw(parser *ps) {
    if (ps->p >= ps->end || *ps->p != '"') {
        fail(ps, "expected a string");
        return NULL;
    }
    ps->p++;
    size_t cap = 32;
    size_t len = 0;
    char *out = malloc(cap);
    if (out == NULL) {
        fail(ps, "out of memory");
        return NULL;
    }
    while (ps->p < ps->end) {
        unsigned char c = (unsigned char)*ps->p++;
        if (c == '"') {
            out[len] = '\0';
            return out;
        }
        if (c < 0x20) {
            fail(ps, "control character in a string");
            free(out);
            return NULL;
        }
        char tmp[4];
        size_t add = 1;
        tmp[0] = (char)c;
        if (c == '\\') {
            if (ps->p >= ps->end) {
                fail(ps, "short escape");
                free(out);
                return NULL;
            }
            char e = *ps->p++;
            switch (e) {
            case '"': tmp[0] = '"'; break;
            case '\\': tmp[0] = '\\'; break;
            case '/': tmp[0] = '/'; break;
            case 'b': tmp[0] = '\b'; break;
            case 'f': tmp[0] = '\f'; break;
            case 'n': tmp[0] = '\n'; break;
            case 'r': tmp[0] = '\r'; break;
            case 't': tmp[0] = '\t'; break;
            case 'u': {
                unsigned cp = 0;
                if (hex4(ps, &cp) != 0) {
                    free(out);
                    return NULL;
                }
                if (cp >= 0xD800 && cp <= 0xDBFF && ps->end - ps->p >= 6 && ps->p[0] == '\\' &&
                    ps->p[1] == 'u') {
                    ps->p += 2;
                    unsigned low = 0;
                    if (hex4(ps, &low) != 0) {
                        free(out);
                        return NULL;
                    }
                    if (low >= 0xDC00 && low <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    }
                }
                add = utf8_put(tmp, cp);
                break;
            }
            default:
                fail(ps, "unknown escape");
                free(out);
                return NULL;
            }
        }
        if (len + add + 1 > cap) {
            while (len + add + 1 > cap) {
                cap *= 2;
            }
            char *grown = realloc(out, cap);
            if (grown == NULL) {
                fail(ps, "out of memory");
                free(out);
                return NULL;
            }
            out = grown;
        }
        memcpy(out + len, tmp, add);
        len += add;
    }
    fail(ps, "unterminated string");
    free(out);
    return NULL;
}

static json_value *parse_object(parser *ps, int depth) {
    json_value *v = new_value(ps, JSON_OBJECT);
    if (v == NULL) {
        return NULL;
    }
    ps->p++; /* { */
    skip_space(ps);
    if (ps->p < ps->end && *ps->p == '}') {
        ps->p++;
        return v;
    }
    for (;;) {
        skip_space(ps);
        char *key = parse_string_raw(ps);
        if (key == NULL) {
            json_free(v);
            return NULL;
        }
        skip_space(ps);
        if (ps->p >= ps->end || *ps->p != ':') {
            fail(ps, "expected ':'");
            free(key);
            json_free(v);
            return NULL;
        }
        ps->p++;
        json_value *item = parse_value(ps, depth + 1);
        if (item == NULL) {
            free(key);
            json_free(v);
            return NULL;
        }
        char **keys = realloc(v->keys, (v->value_count + 1) * sizeof(*keys));
        json_value **values = realloc(v->values, (v->value_count + 1) * sizeof(*values));
        if (keys == NULL || values == NULL) {
            free(key);
            json_free(item);
            json_free(v);
            free(keys);
            free(values);
            fail(ps, "out of memory");
            return NULL;
        }
        v->keys = keys;
        v->values = values;
        v->keys[v->value_count] = key;
        v->values[v->value_count] = item;
        v->value_count++;
        skip_space(ps);
        if (ps->p < ps->end && *ps->p == ',') {
            ps->p++;
            continue;
        }
        if (ps->p < ps->end && *ps->p == '}') {
            ps->p++;
            return v;
        }
        fail(ps, "expected ',' or '}'");
        json_free(v);
        return NULL;
    }
}

static json_value *parse_array(parser *ps, int depth) {
    json_value *v = new_value(ps, JSON_ARRAY);
    if (v == NULL) {
        return NULL;
    }
    ps->p++; /* [ */
    skip_space(ps);
    if (ps->p < ps->end && *ps->p == ']') {
        ps->p++;
        return v;
    }
    for (;;) {
        json_value *item = parse_value(ps, depth + 1);
        if (item == NULL) {
            json_free(v);
            return NULL;
        }
        json_value **items = realloc(v->items, (v->item_count + 1) * sizeof(*items));
        if (items == NULL) {
            json_free(item);
            json_free(v);
            fail(ps, "out of memory");
            return NULL;
        }
        v->items = items;
        v->items[v->item_count++] = item;
        skip_space(ps);
        if (ps->p < ps->end && *ps->p == ',') {
            ps->p++;
            continue;
        }
        if (ps->p < ps->end && *ps->p == ']') {
            ps->p++;
            return v;
        }
        fail(ps, "expected ',' or ']'");
        json_free(v);
        return NULL;
    }
}

static json_value *parse_number(parser *ps) {
    const char *start = ps->p;
    if (ps->p < ps->end && (*ps->p == '-' || *ps->p == '+')) {
        ps->p++;
    }
    int digits = 0;
    while (ps->p < ps->end && *ps->p >= '0' && *ps->p <= '9') {
        ps->p++;
        digits++;
    }
    if (ps->p < ps->end && *ps->p == '.') {
        ps->p++;
        while (ps->p < ps->end && *ps->p >= '0' && *ps->p <= '9') {
            ps->p++;
            digits++;
        }
    }
    if (digits == 0) {
        fail(ps, "expected a number");
        return NULL;
    }
    if (ps->p < ps->end && (*ps->p == 'e' || *ps->p == 'E')) {
        ps->p++;
        if (ps->p < ps->end && (*ps->p == '-' || *ps->p == '+')) {
            ps->p++;
        }
        while (ps->p < ps->end && *ps->p >= '0' && *ps->p <= '9') {
            ps->p++;
        }
    }
    size_t n = (size_t)(ps->p - start);
    char tmp[64];
    if (n >= sizeof(tmp)) {
        fail(ps, "number too long");
        return NULL;
    }
    memcpy(tmp, start, n);
    tmp[n] = '\0';
    json_value *v = new_value(ps, JSON_NUMBER);
    if (v != NULL) {
        v->number = strtod(tmp, NULL);
    }
    return v;
}

static json_value *parse_value(parser *ps, int depth) {
    if (depth > JSON_MAX_DEPTH) {
        fail(ps, "nesting too deep");
        return NULL;
    }
    skip_space(ps);
    if (ps->p >= ps->end) {
        fail(ps, "unexpected end of input");
        return NULL;
    }
    switch (*ps->p) {
    case '{':
        return parse_object(ps, depth);
    case '[':
        return parse_array(ps, depth);
    case '"': {
        char *s = parse_string_raw(ps);
        if (s == NULL) {
            return NULL;
        }
        json_value *v = new_value(ps, JSON_STRING);
        if (v == NULL) {
            free(s);
            return NULL;
        }
        v->string = s;
        return v;
    }
    case 't':
        if (ps->end - ps->p >= 4 && memcmp(ps->p, "true", 4) == 0) {
            ps->p += 4;
            json_value *v = new_value(ps, JSON_BOOL);
            if (v != NULL) {
                v->boolean = 1;
            }
            return v;
        }
        break;
    case 'f':
        if (ps->end - ps->p >= 5 && memcmp(ps->p, "false", 5) == 0) {
            ps->p += 5;
            return new_value(ps, JSON_BOOL);
        }
        break;
    case 'n':
        if (ps->end - ps->p >= 4 && memcmp(ps->p, "null", 4) == 0) {
            ps->p += 4;
            return new_value(ps, JSON_NULL);
        }
        break;
    default:
        return parse_number(ps);
    }
    fail(ps, "invalid JSON value");
    return NULL;
}

json_value *json_parse(const char *data, size_t len, char *err, size_t errlen) {
    if (err != NULL && errlen > 0) {
        err[0] = '\0';
    }
    parser ps = {.p = data, .end = data + len, .err = err, .errlen = errlen};
    json_value *v = parse_value(&ps, 0);
    if (v == NULL) {
        return NULL;
    }
    skip_space(&ps);
    if (ps.p != ps.end) {
        fail(&ps, "trailing data");
        json_free(v);
        return NULL;
    }
    return v;
}

void json_free(json_value *v) {
    if (v == NULL) {
        return;
    }
    free(v->string);
    for (size_t i = 0; i < v->item_count; i++) {
        json_free(v->items[i]);
    }
    free(v->items);
    for (size_t i = 0; i < v->value_count; i++) {
        free(v->keys[i]);
        json_free(v->values[i]);
    }
    free(v->keys);
    free(v->values);
    free(v);
}

const json_value *json_get(const json_value *object, const char *key) {
    if (object == NULL || object->type != JSON_OBJECT) {
        return NULL;
    }
    for (size_t i = 0; i < object->value_count; i++) {
        if (strcmp(object->keys[i], key) == 0) {
            return object->values[i];
        }
    }
    return NULL;
}

const char *json_string(const json_value *value) {
    return value != NULL && value->type == JSON_STRING ? value->string : NULL;
}

int json_bool(const json_value *value, int fallback) {
    return value != NULL && value->type == JSON_BOOL ? value->boolean : fallback;
}

int json_int(const json_value *value, int *out) {
    if (value == NULL || value->type != JSON_NUMBER) {
        return -1;
    }
    double d = value->number;
    if (!isfinite(d) || d < -2147483648.0 || d > 2147483647.0) {
        return -1;
    }
    int n = (int)d;
    if ((double)n != d) {
        return -1;
    }
    *out = n;
    return 0;
}

void jw_init(json_writer *w) {
    memset(w, 0, sizeof(*w));
    w->ok = 1;
}

void jw_free(json_writer *w) {
    free(w->buf);
    memset(w, 0, sizeof(*w));
}

static int jw_reserve(json_writer *w, size_t add) {
    if (!w->ok) {
        return -1;
    }
    if (w->len + add + 1 <= w->cap) {
        return 0;
    }
    size_t cap = w->cap ? w->cap : 128;
    while (cap < w->len + add + 1) {
        cap *= 2;
    }
    char *grown = realloc(w->buf, cap);
    if (grown == NULL) {
        w->ok = 0;
        return -1;
    }
    w->buf = grown;
    w->cap = cap;
    return 0;
}

void jw_raw(json_writer *w, const char *s) {
    size_t n = strlen(s);
    if (jw_reserve(w, n) != 0) {
        return;
    }
    memcpy(w->buf + w->len, s, n);
    w->len += n;
    w->buf[w->len] = '\0';
}

char *json_escape(const char *s) {
    if (s == NULL) {
        return strdup("");
    }
    size_t cap = strlen(s) * 6 + 1;
    char *out = malloc(cap);
    if (out == NULL) {
        return NULL;
    }
    size_t n = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
        case '"': out[n++] = '\\'; out[n++] = '"'; break;
        case '\\': out[n++] = '\\'; out[n++] = '\\'; break;
        case '\b': out[n++] = '\\'; out[n++] = 'b'; break;
        case '\f': out[n++] = '\\'; out[n++] = 'f'; break;
        case '\n': out[n++] = '\\'; out[n++] = 'n'; break;
        case '\r': out[n++] = '\\'; out[n++] = 'r'; break;
        case '\t': out[n++] = '\\'; out[n++] = 't'; break;
        default:
            if (*p < 0x20) {
                n += (size_t)snprintf(out + n, cap - n, "\\u%04x", *p);
            } else {
                out[n++] = (char)*p;
            }
        }
    }
    out[n] = '\0';
    return out;
}

void jw_string(json_writer *w, const char *s) {
    char *escaped = json_escape(s);
    if (escaped == NULL) {
        w->ok = 0;
        return;
    }
    if (jw_reserve(w, strlen(escaped) + 2) != 0) {
        free(escaped);
        return;
    }
    w->buf[w->len++] = '"';
    size_t n = strlen(escaped);
    memcpy(w->buf + w->len, escaped, n);
    w->len += n;
    w->buf[w->len++] = '"';
    w->buf[w->len] = '\0';
    free(escaped);
}

void jw_int(json_writer *w, long long v) {
    char tmp[32];
    snprintf(tmp, sizeof(tmp), "%lld", v);
    jw_raw(w, tmp);
}

void jw_double(json_writer *w, double v) {
    char tmp[64];
    snprintf(tmp, sizeof(tmp), "%.17g", v);
    jw_raw(w, tmp);
}

void jw_bool(json_writer *w, int v) { jw_raw(w, v ? "true" : "false"); }
void jw_null(json_writer *w) { jw_raw(w, "null"); }

void jw_key(json_writer *w, const char *key) {
    jw_string(w, key);
    jw_raw(w, ":");
}

void jw_object_open(json_writer *w) { jw_raw(w, "{"); }
void jw_object_close(json_writer *w) { jw_raw(w, "}"); }
void jw_array_open(json_writer *w) { jw_raw(w, "["); }
void jw_array_close(json_writer *w) { jw_raw(w, "]"); }

/* The writer is append-only, so the separator rules are kept by callers via
 * jw_element, which knows whether this is the first element of the current
 * container from the trailing byte. */
void jw_element(json_writer *w) {
    if (!w->ok || w->len == 0) {
        return;
    }
    char last = w->buf[w->len - 1];
    if (last != '{' && last != '[' && last != ':' && last != ',') {
        jw_raw(w, ",");
    }
}
