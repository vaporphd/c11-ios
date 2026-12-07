/*
 * c11-ios — src/bplist.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include "bplist.h"

#include <stdlib.h>
#include <string.h>

struct bpl_obj {
    bpl_kind kind;
    int64_t integer;
    uint64_t uid;
    bpl_obj *ref;
    char *string;
    uint8_t *data;
    size_t data_len;
    bpl_obj **items;
    size_t item_count;
    char **keys;
    bpl_obj **values;
    size_t pair_count;
    size_t index;
};

static void put_be(uint8_t *p, uint64_t v, size_t n) {
    for (size_t i = 0; i < n; i++) {
        p[i] = (uint8_t)(v >> (8 * (n - 1 - i)));
    }
}

bpl_obj *bpl_string(const char *s) {
    bpl_obj *o = calloc(1, sizeof(*o));
    if (o == NULL) {
        return NULL;
    }
    o->kind = BPL_STRING;
    o->string = strdup(s);
    return o;
}

bpl_obj *bpl_data(const void *data, size_t len) {
    bpl_obj *o = calloc(1, sizeof(*o));
    if (o == NULL) {
        return NULL;
    }
    o->kind = BPL_DATA;
    o->data = malloc(len ? len : 1);
    if (o->data == NULL) {
        free(o);
        return NULL;
    }
    memcpy(o->data, data, len);
    o->data_len = len;
    return o;
}

bpl_obj *bpl_int(int64_t value) {
    bpl_obj *o = calloc(1, sizeof(*o));
    if (o != NULL) {
        o->kind = BPL_INT;
        o->integer = value;
    }
    return o;
}

bpl_obj *bpl_bool(bool value) {
    bpl_obj *o = calloc(1, sizeof(*o));
    if (o != NULL) {
        o->kind = BPL_BOOL;
        o->integer = value ? 1 : 0;
    }
    return o;
}

bpl_obj *bpl_ref(bpl_obj *target) {
    bpl_obj *o = calloc(1, sizeof(*o));
    if (o != NULL) {
        o->kind = BPL_REF;
        o->ref = target;
    }
    return o;
}

bpl_obj *bpl_uid(uint64_t value) {
    bpl_obj *o = calloc(1, sizeof(*o));
    if (o != NULL) {
        o->kind = BPL_UID;
        o->uid = value;
    }
    return o;
}

bpl_obj *bpl_array(bpl_obj **items, size_t count) {
    bpl_obj *o = calloc(1, sizeof(*o));
    if (o != NULL) {
        o->kind = BPL_ARRAY;
        o->items = items;
        o->item_count = count;
    }
    return o;
}

bpl_obj *bpl_dict(char **keys, bpl_obj **values, size_t count) {
    bpl_obj *o = calloc(1, sizeof(*o));
    if (o != NULL) {
        o->kind = BPL_DICT;
        o->keys = keys;
        o->values = values;
        o->pair_count = count;
    }
    return o;
}

void bpl_free(bpl_obj *obj) {
    if (obj == NULL) {
        return;
    }
    for (size_t i = 0; i < obj->item_count; i++) {
        bpl_free(obj->items[i]);
    }
    free(obj->items);
    for (size_t i = 0; i < obj->pair_count; i++) {
        free(obj->keys[i]);
        bpl_free(obj->values[i]);
    }
    free(obj->keys);
    free(obj->values);
    free(obj->string);
    free(obj->data);
    free(obj);
}

/* ------------------------------------------------------------------ */
/* Encoder                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    uint8_t *buf;
    size_t len;
    size_t cap;
    int ok;
} out_buf;

static void out_bytes(out_buf *o, const void *p, size_t n) {
    if (!o->ok || o->len + n > o->cap) {
        o->ok = 0;
        return;
    }
    memcpy(o->buf + o->len, p, n);
    o->len += n;
}

static void out_be(out_buf *o, uint64_t v, size_t n) {
    uint8_t tmp[8];
    put_be(tmp, v, n);
    out_bytes(o, tmp, n);
}

static size_t int_bytes(int64_t v) {
    uint64_t u = v < 0 ? (uint64_t)v : (uint64_t)v;
    if (u <= 0xff) {
        return 1;
    }
    if (u <= 0xffff) {
        return 2;
    }
    if (u <= 0xffffffffULL) {
        return 4;
    }
    return 8;
}

static void encode_int(out_buf *o, int64_t v, size_t n) {
    uint8_t marker = (uint8_t)(0x10 | (n == 1 ? 0 : n == 2 ? 1 : n == 4 ? 2 : 3));
    out_bytes(o, &marker, 1);
    out_be(o, (uint64_t)v, n);
}

static void encode_length(out_buf *o, uint8_t base, size_t count) {
    if (count < 15) {
        uint8_t marker = (uint8_t)(base | count);
        out_bytes(o, &marker, 1);
    } else {
        uint8_t marker = (uint8_t)(base | 0x0f);
        out_bytes(o, &marker, 1);
        encode_int(o, (int64_t)count, int_bytes((int64_t)count));
    }
}

/* Builds the object bodies. Objects are numbered in creation order, which is
 * what the references use. */
typedef struct {
    bpl_obj **objs;
    size_t count;
    size_t cap;
    uint8_t **bodies;
    size_t *lens;
} flat;

static int flatten(flat *f, bpl_obj *o) {
    if (f->count == f->cap) {
        size_t cap = f->cap ? f->cap * 2 : 16;
        bpl_obj **objs = realloc(f->objs, cap * sizeof(*objs));
        uint8_t **bodies = realloc(f->bodies, cap * sizeof(*bodies));
        size_t *lens = realloc(f->lens, cap * sizeof(*lens));
        if (objs == NULL || bodies == NULL || lens == NULL) {
            free(objs);
            free(bodies);
            free(lens);
            return -1;
        }
        f->objs = objs;
        f->bodies = bodies;
        f->lens = lens;
        f->cap = cap;
    }
    size_t index = f->count++;
    o->index = index;
    f->objs[index] = o;
    for (size_t i = 0; i < o->item_count; i++) {
        if (flatten(f, o->items[i]) != 0) {
            return -1;
        }
    }
    for (size_t i = 0; i < o->pair_count; i++) {
        if (flatten(f, o->values[i]) != 0) {
            return -1;
        }
    }
    return 0;
}

static int encode_body(flat *f, bpl_obj *o, size_t ref_size) {
    uint8_t small[1024];
    size_t need = 1 + (o->kind == BPL_STRING ? strlen(o->string) : 0) +
                  (o->kind == BPL_DATA ? o->data_len : 0) +
                  (o->item_count + o->pair_count) * ref_size + 16;
    uint8_t *buf = need <= sizeof(small) ? small : malloc(need);
    if (buf == NULL) {
        return -1;
    }
    out_buf b = {.buf = buf, .len = 0, .cap = need, .ok = 1};
    out_buf *out = &b;
    switch (o->kind) {
    case BPL_STRING: {
        size_t n = strlen(o->string);
        encode_length(out, 0x50, n);
        out_bytes(out, o->string, n);
        break;
    }
    case BPL_INT: {
        size_t n = int_bytes(o->integer);
        encode_int(out, o->integer, n);
        break;
    }
    case BPL_BOOL: {
        uint8_t marker = o->integer ? 0x09 : 0x08;
        out_bytes(out, &marker, 1);
        break;
    }
    case BPL_DATA:
        encode_length(out, 0x40, o->data_len);
        out_bytes(out, o->data, o->data_len);
        break;
    case BPL_REF:
    case BPL_UID: {
        uint64_t v = o->kind == BPL_REF ? (o->ref ? o->ref->index : 0) : o->uid;
        size_t n = 1;
        while (n < 8 && (v >> (8 * n)) != 0) {
            n++;
        }
        uint8_t marker = (uint8_t)(0x80 | (n - 1));
        out_bytes(out, &marker, 1);
        out_be(out, v, n);
        break;
    }
    case BPL_ARRAY:
        encode_length(out, 0xa0, o->item_count);
        for (size_t i = 0; i < o->item_count; i++) {
            out_be(out, o->items[i]->index, ref_size);
        }
        break;
    default:
        return -1;
    }
    if (!out->ok) {
        if (buf != small) {
            free(buf);
        }
        return -1;
    }
    f->bodies[o->index] = malloc(out->len);
    if (f->bodies[o->index] == NULL) {
        if (buf != small) {
            free(buf);
        }
        return -1;
    }
    memcpy(f->bodies[o->index], out->buf, out->len);
    f->lens[o->index] = out->len;
    if (buf != small) {
        free(buf);
    }
    return 0;
}

size_t bpl_encode(const bpl_obj *root_const, uint8_t *out, size_t cap) {
    bpl_obj *root = (bpl_obj *)root_const;
    flat f = {0};
    if (flatten(&f, root) != 0) {
        free(f.objs);
        free(f.bodies);
        free(f.lens);
        return 0;
    }
    size_t ref_size = f.count <= 0xff ? 1 : f.count <= 0xffff ? 2 : 4;
    size_t extra = 0;
    for (size_t i = 0; i < f.count; i++) {
        if (f.objs[i]->kind == BPL_DICT) {
            extra += f.objs[i]->pair_count;
        }
    }
    size_t total_objs = f.count + extra;
    bpl_obj **objs = realloc(f.objs, total_objs * sizeof(*objs));
    uint8_t **bodies = realloc(f.bodies, total_objs * sizeof(*bodies));
    size_t *lens = realloc(f.lens, total_objs * sizeof(*lens));
    if (objs == NULL || bodies == NULL || lens == NULL) {
        free(objs);
        free(bodies);
        free(lens);
        return 0;
    }
    f.objs = objs;
    f.bodies = bodies;
    f.lens = lens;

    /* Keys are encoded as their own objects after the flattened tree. */
    size_t key_index = f.count;
    size_t *first_key = calloc(f.count, sizeof(size_t));
    if (first_key == NULL) {
        return 0;
    }
    for (size_t i = 0; i < f.count; i++) {
        first_key[i] = key_index;
        if (f.objs[i]->kind == BPL_DICT) {
            key_index += f.objs[i]->pair_count;
        }
    }

    out_buf w = {.buf = out, .len = 0, .cap = cap, .ok = 1};
    out_bytes(&w, "bplist00", 8);
    size_t *offsets = calloc(total_objs, sizeof(size_t));
    if (offsets == NULL) {
        free(first_key);
        return 0;
    }

    for (size_t i = 0; i < f.count; i++) {
        bpl_obj *o = f.objs[i];
        if (o->kind == BPL_DICT) {
            out_buf b = {.buf = NULL, .len = 0, .cap = 0, .ok = 1};
            size_t size = 1 + o->pair_count * ref_size * 2 + 8;
            b.buf = malloc(size);
            if (b.buf == NULL) {
                b.ok = 0;
            } else {
                b.cap = size;
            }
            encode_length(&b, 0xd0, o->pair_count);
            for (size_t k = 0; k < o->pair_count; k++) {
                out_be(&b, first_key[i] + k, ref_size);
            }
            for (size_t k = 0; k < o->pair_count; k++) {
                out_be(&b, o->values[k]->index, ref_size);
            }
            if (!b.ok) {
                free(b.buf);
                free(offsets);
                free(first_key);
                return 0;
            }
            f.bodies[i] = b.buf;
            f.lens[i] = b.len;
            continue;
        }
        if (encode_body(&f, o, ref_size) != 0) {
            free(offsets);
            free(first_key);
            return 0;
        }
    }
    /* Key strings, in the same order the references use. */
    size_t key_pos = f.count;
    for (size_t i = 0; i < f.count; i++) {
        if (f.objs[i]->kind != BPL_DICT) {
            continue;
        }
        for (size_t k = 0; k < f.objs[i]->pair_count; k++) {
            uint8_t body[1024];
            out_buf b = {.buf = body, .len = 0, .cap = sizeof(body), .ok = 1};
            encode_length(&b, 0x50, strlen(f.objs[i]->keys[k]));
            out_bytes(&b, f.objs[i]->keys[k], strlen(f.objs[i]->keys[k]));
            if (!b.ok) {
                free(offsets);
                free(first_key);
                return 0;
            }
            f.bodies[key_pos] = malloc(b.len);
            if (f.bodies[key_pos] == NULL) {
                free(offsets);
                free(first_key);
                return 0;
            }
            memcpy(f.bodies[key_pos], b.buf, b.len);
            f.lens[key_pos] = b.len;
            key_pos++;
        }
    }

    for (size_t i = 0; i < total_objs; i++) {
        offsets[i] = w.len;
        out_bytes(&w, f.bodies[i], f.lens[i]);
    }
    size_t offset_table = w.len;
    size_t off_size = w.len + total_objs * 8 > 0xffff ? 4 : 2;
    for (size_t i = 0; i < total_objs; i++) {
        out_be(&w, offsets[i], off_size);
    }
    if (!w.ok) {
        free(offsets);
        free(first_key);
        return 0;
    }
    uint8_t trailer[32] = {0};
    trailer[6] = (uint8_t)off_size;
    trailer[7] = (uint8_t)ref_size;
    put_be(trailer + 8, total_objs, 8);
    put_be(trailer + 16, 0, 8);
    put_be(trailer + 24, offset_table, 8);
    out_bytes(&w, trailer, sizeof(trailer));

    for (size_t i = 0; i < total_objs; i++) {
        free(f.bodies[i]);
    }
    free(f.objs);
    free(f.bodies);
    free(f.lens);
    free(offsets);
    free(first_key);
    return w.ok ? w.len : 0;
}

size_t bpl_archive_string(const char *s, uint8_t *out, size_t cap) {
    bpl_obj **top_vals = calloc(4, sizeof(bpl_obj *));
    char **top_keys = calloc(4, sizeof(char *));
    bpl_obj **objects = calloc(2, sizeof(bpl_obj *));
    char **top_dict_keys = calloc(1, sizeof(char *));
    bpl_obj **top_dict_vals = calloc(1, sizeof(bpl_obj *));
    if (!top_vals || !top_keys || !objects || !top_dict_keys || !top_dict_vals) {
        return 0;
    }
    top_keys[0] = strdup("$archiver");
    top_vals[0] = bpl_string("NSKeyedArchiver");
    top_keys[1] = strdup("$objects");
    objects[0] = bpl_string("$null");
    objects[1] = bpl_string(s);
    top_vals[1] = bpl_array(objects, 2);
    top_dict_keys[0] = strdup("root");
    top_dict_vals[0] = bpl_uid(1);
    top_vals[2] = bpl_dict(top_dict_keys, top_dict_vals, 1);
    top_keys[2] = strdup("$top");
    top_keys[3] = strdup("$version");
    top_vals[3] = bpl_int(100000);
    bpl_obj *root = bpl_dict(top_keys, top_vals, 4);
    if (root == NULL) {
        return 0;
    }
    size_t n = bpl_encode(root, out, cap);
    bpl_free(root);
    return n;
}

/* ------------------------------------------------------------------ */
/* Decoder                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    const uint8_t *p;
    size_t len;
    size_t off_size;
    size_t ref_size;
    uint64_t num_objects;
    uint64_t top_object;
    uint64_t table;
} decoder;

static uint64_t read_be(const uint8_t *p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) {
        v = (v << 8) | p[i];
    }
    return v;
}

static bpl_value *decode_object(decoder *d, uint64_t index, int depth);

static bpl_value *new_value(bpl_kind kind) {
    bpl_value *v = calloc(1, sizeof(*v));
    if (v != NULL) {
        v->kind = kind;
    }
    return v;
}

void bpl_value_free(bpl_value *v) {
    if (v == NULL) {
        return;
    }
    for (size_t i = 0; i < v->item_count; i++) {
        bpl_value_free(v->items[i]);
    }
    free(v->items);
    for (size_t i = 0; i < v->pair_count; i++) {
        free(v->keys[i]);
        bpl_value_free(v->values[i]);
    }
    free(v->keys);
    free(v->values);
    free(v->string);
    free(v->data);
    free(v);
}

static bpl_value *decode_object(decoder *d, uint64_t index, int depth) {
    if (depth > 64 || index >= d->num_objects) {
        return NULL;
    }
    size_t off = (size_t)read_be(d->p + d->table + index * d->off_size, d->off_size);
    if (off >= d->len) {
        return NULL;
    }
    uint8_t marker = d->p[off];
    size_t pos = off + 1;
    uint8_t type = marker >> 4;
    uint8_t info = marker & 0x0f;
    bpl_value *v = NULL;

    switch (type) {
    case 0x0:
        if (info == 0x0) {
            v = new_value(BPL_NULL);
        } else if (info == 0x8 || info == 0x9) {
            v = new_value(BPL_BOOL);
            if (v) {
                v->boolean = info == 0x9;
            }
        }
        break;
    case 0x1: {
        size_t n = (size_t)1 << info;
        if (pos + n > d->len || n > 16) {
            return NULL;
        }
        v = new_value(BPL_INT);
        if (v) {
            /* Apple writes some IDs as 128-bit integers; keep the low word. */
            v->integer = (int64_t)(n <= 8 ? read_be(d->p + pos, n)
                                          : read_be(d->p + pos + n - 8, 8));
        }
        break;
    }
    case 0x2: {
        size_t n = (size_t)1 << info;
        if (pos + n > d->len) {
            return NULL;
        }
        uint64_t raw = read_be(d->p + pos, n);
        v = new_value(BPL_REAL);
        if (v) {
            memcpy(&v->real, &raw, sizeof(double));
        }
        break;
    }
    case 0x4: {
        size_t n = info;
        if (info == 0xf) {
            if (pos >= d->len || (d->p[pos] >> 4) != 0x1) {
                return NULL;
            }
            size_t len_bytes = (size_t)1 << (d->p[pos] & 0x0f);
            if (len_bytes > 8 || pos + 1 + len_bytes > d->len) {
                return NULL;
            }
            n = (size_t)read_be(d->p + pos + 1, len_bytes);
            pos += 1 + len_bytes;
        }
        if (pos + n > d->len) {
            return NULL;
        }
        v = new_value(BPL_DATA);
        if (v) {
            v->data = malloc(n ? n : 1);
            if (v->data) {
                memcpy(v->data, d->p + pos, n);
                v->data_len = n;
            }
        }
        break;
    }
    case 0x5:
    case 0x6: {
        size_t n = info;
        if (info == 0xf) {
            if (pos >= d->len || (d->p[pos] >> 4) != 0x1) {
                return NULL;
            }
            size_t len_bytes = (size_t)1 << (d->p[pos] & 0x0f);
            if (len_bytes > 8 || pos + 1 + len_bytes > d->len) {
                return NULL;
            }
            n = (size_t)read_be(d->p + pos + 1, len_bytes);
            pos += 1 + len_bytes;
        }
        size_t bytes = type == 0x6 ? n * 2 : n;
        if (pos + bytes > d->len) {
            return NULL;
        }
        v = new_value(BPL_STRING);
        if (v) {
            if (type == 0x6) {
                /* UTF-16BE code units; decode to UTF-8 for C callers. */
                v->string = malloc(n * 3 + 1);
                if (v->string != NULL) {
                    size_t out = 0;
                    for (size_t i = 0; i < n; i++) {
                        uint32_t unit = (uint32_t)read_be(d->p + pos + i * 2, 2);
                        uint32_t cp = unit;
                        if (unit >= 0xd800 && unit <= 0xdbff && i + 1 <= n - 1) {
                            uint32_t low = (uint32_t)read_be(d->p + pos + (i + 1) * 2, 2);
                            if (low >= 0xdc00 && low <= 0xdfff) {
                                cp = 0x10000 + ((unit - 0xd800) << 10) + (low - 0xdc00);
                                i++;
                            }
                        }
                        if (cp < 0x80) {
                            v->string[out++] = (char)cp;
                        } else if (cp < 0x800) {
                            v->string[out++] = (char)(0xc0 | (cp >> 6));
                            v->string[out++] = (char)(0x80 | (cp & 0x3f));
                        } else if (cp < 0x10000) {
                            v->string[out++] = (char)(0xe0 | (cp >> 12));
                            v->string[out++] = (char)(0x80 | ((cp >> 6) & 0x3f));
                            v->string[out++] = (char)(0x80 | (cp & 0x3f));
                        } else {
                            v->string[out++] = (char)(0xf0 | (cp >> 18));
                            v->string[out++] = (char)(0x80 | ((cp >> 12) & 0x3f));
                            v->string[out++] = (char)(0x80 | ((cp >> 6) & 0x3f));
                            v->string[out++] = (char)(0x80 | (cp & 0x3f));
                        }
                    }
                    v->string[out] = 0;
                }
            } else {
                v->string = malloc(n + 1);
                if (v->string) {
                    memcpy(v->string, d->p + pos, n);
                    v->string[n] = 0;
                }
            }
        }
        break;
    }
    case 0x8: {
        size_t n = (size_t)info + 1;
        if (pos + n > d->len || n > 8) {
            return NULL;
        }
        v = new_value(BPL_UID);
        if (v) {
            v->uid = read_be(d->p + pos, n);
        }
        break;
    }
    case 0xa:
    case 0xd: {
        size_t count = info;
        if (info == 0xf) {
            if (pos >= d->len || (d->p[pos] >> 4) != 0x1) {
                return NULL;
            }
            size_t len_bytes = (size_t)1 << (d->p[pos] & 0x0f);
            if (len_bytes > 8 || pos + 1 + len_bytes > d->len) {
                return NULL;
            }
            count = (size_t)read_be(d->p + pos + 1, len_bytes);
            pos += 1 + len_bytes;
        }
        bool is_dict = type == 0xd;
        size_t need = count * d->ref_size * (is_dict ? 2 : 1);
        if (pos + need > d->len) {
            return NULL;
        }
        v = new_value(is_dict ? BPL_DICT : BPL_ARRAY);
        if (v == NULL) {
            return NULL;
        }
        if (is_dict) {
            v->keys = calloc(count ? count : 1, sizeof(char *));
            v->values = calloc(count ? count : 1, sizeof(bpl_value *));
            if (v->keys == NULL || v->values == NULL) {
                return NULL;
            }
            for (size_t i = 0; i < count; i++) {
                uint64_t key_ref = read_be(d->p + pos + i * d->ref_size, d->ref_size);
                uint64_t val_ref =
                    read_be(d->p + pos + (count + i) * d->ref_size, d->ref_size);
                bpl_value *key = decode_object(d, key_ref, depth + 1);
                bpl_value *val = decode_object(d, val_ref, depth + 1);
                if (key == NULL || key->kind != BPL_STRING || val == NULL) {
                    return NULL;
                }
                v->keys[i] = strdup(key->string);
                v->values[i] = val;
                v->pair_count = i + 1;
            }
        } else {
            v->items = calloc(count ? count : 1, sizeof(bpl_value *));
            if (v->items == NULL) {
                return NULL;
            }
            for (size_t i = 0; i < count; i++) {
                uint64_t ref = read_be(d->p + pos + i * d->ref_size, d->ref_size);
                v->items[i] = decode_object(d, ref, depth + 1);
                if (v->items[i] == NULL) {
                    return NULL;
                }
                v->item_count = i + 1;
            }
        }
        break;
    }
    default:
        return NULL;
    }
    if (v == NULL) {
        return NULL;
    }
    return v;
}

bpl_value *bpl_decode(const uint8_t *buf, size_t len) {
    if (len < 40 || memcmp(buf, "bplist00", 8) != 0) {
        return NULL;
    }
    const uint8_t *t = buf + len - 32;
    decoder d = {.p = buf, .len = len, .off_size = t[6], .ref_size = t[7]};
    d.num_objects = read_be(t + 8, 8);
    d.top_object = read_be(t + 16, 8);
    d.table = read_be(t + 24, 8);
    if (d.off_size == 0 || d.off_size > 8 || d.ref_size == 0 || d.ref_size > 8 ||
        d.num_objects == 0 || d.top_object >= d.num_objects || d.table >= len) {
        return NULL;
    }
    if (d.num_objects > 1000000) {
        return NULL;
    }
    bpl_value *root = decode_object(&d, d.top_object, 0);
    return root;
}

const bpl_value *bpl_dict_get(const bpl_value *value, const char *key) {
    if (value == NULL || value->kind != BPL_DICT) {
        return NULL;
    }
    for (size_t i = 0; i < value->pair_count; i++) {
        if (strcmp(value->keys[i], key) == 0) {
            return value->values[i];
        }
    }
    return NULL;
}

static bpl_value *resolve(decoder *d, const bpl_value *archive, uint64_t uid, int depth) {
    const bpl_value *objects = bpl_dict_get(archive, "$objects");
    if (objects == NULL || objects->kind != BPL_ARRAY || depth > 32) {
        return NULL;
    }
    (void)d;
    if (uid >= objects->item_count) {
        return NULL;
    }
    return (bpl_value *)objects->items[uid];
}

/* ------------------------------------------------------------------ */
/* NSKeyedArchiver builder                                             */
/* ------------------------------------------------------------------ */

struct bpl_arch {
    bpl_obj **objects;
    size_t count;
    size_t cap;
    size_t meta_dict;
    size_t meta_array;
};

static size_t arch_push(bpl_arch *a, bpl_obj *obj) {
    if (a->count == a->cap) {
        size_t cap = a->cap ? a->cap * 2 : 16;
        bpl_obj **grown = realloc(a->objects, cap * sizeof(*grown));
        if (grown == NULL) {
            return (size_t)-1;
        }
        a->objects = grown;
        a->cap = cap;
    }
    a->objects[a->count] = obj;
    return a->count++;
}

static bpl_obj *meta_object(const char *classname) {
    char **keys = calloc(2, sizeof(char *));
    bpl_obj **values = calloc(2, sizeof(bpl_obj *));
    bpl_obj **classes = calloc(1, sizeof(bpl_obj *));
    if (!keys || !values || !classes) {
        return NULL;
    }
    classes[0] = bpl_string(classname);
    keys[0] = strdup("$classes");
    values[0] = bpl_array(classes, 1);
    keys[1] = strdup("$classname");
    values[1] = bpl_string(classname);
    return bpl_dict(keys, values, 2);
}

bpl_arch *bpl_arch_new(void) {
    bpl_arch *a = calloc(1, sizeof(*a));
    if (a == NULL) {
        return NULL;
    }
    /* UID 0 always means $null to NSKeyedUnarchiver, so reserve it. */
    bpl_obj *null_obj = bpl_string("$null");
    bpl_obj *dict_meta = meta_object("NSDictionary");
    bpl_obj *array_meta = meta_object("NSArray");
    if (null_obj == NULL || dict_meta == NULL || array_meta == NULL) {
        bpl_free(null_obj);
        bpl_free(dict_meta);
        bpl_free(array_meta);
        free(a);
        return NULL;
    }
    if (arch_push(a, null_obj) == (size_t)-1) {
        bpl_free(null_obj);
        free(a);
        return NULL;
    }
    a->meta_dict = arch_push(a, dict_meta);
    a->meta_array = arch_push(a, array_meta);
    if (a->meta_dict == (size_t)-1 || a->meta_array == (size_t)-1) {
        bpl_arch_free(a);
        return NULL;
    }
    return a;
}

static bpl_obj *arch_add(bpl_arch *a, const bpl_obj *value, int depth);

static bpl_obj *arch_scalar(bpl_arch *a, const bpl_obj *value) {
    bpl_obj *copy = NULL;
    if (value->kind == BPL_STRING) {
        copy = bpl_string(value->string);
    } else if (value->kind == BPL_DATA) {
        copy = bpl_data(value->data, value->data_len);
    } else if (value->kind == BPL_INT) {
        copy = bpl_int(value->integer);
    } else if (value->kind == BPL_BOOL) {
        copy = bpl_bool(value->integer != 0);
    }
    if (copy == NULL) {
        return NULL;
    }
    size_t index = arch_push(a, copy);
    if (index == (size_t)-1) {
        bpl_free(copy);
        return NULL;
    }
    return bpl_uid(index);
}

/* Encodes a bool as an int: NSKeyedArchiver writes numbers as plain ints. */
static bpl_obj *arch_add(bpl_arch *a, const bpl_obj *value, int depth) {
    if (value == NULL || depth > 32) {
        return NULL;
    }
    if (value->kind == BPL_STRING || value->kind == BPL_INT || value->kind == BPL_BOOL ||
        value->kind == BPL_DATA) {
        return arch_scalar(a, value);
    }
    if (value->kind == BPL_ARRAY) {
        bpl_obj **refs = calloc(value->item_count ? value->item_count : 1, sizeof(bpl_obj *));
        if (refs == NULL) {
            return NULL;
        }
        for (size_t i = 0; i < value->item_count; i++) {
            refs[i] = arch_add(a, value->items[i], depth + 1);
            if (refs[i] == NULL) {
                for (size_t j = 0; j < i; j++) {
                    bpl_free(refs[j]);
                }
                free(refs);
                return NULL;
            }
        }
        char **keys = calloc(2, sizeof(char *));
        bpl_obj **vals = calloc(2, sizeof(bpl_obj *));
        if (!keys || !vals) {
            free(keys);
            free(vals);
            free(refs);
            return NULL;
        }
        keys[0] = strdup("$class");
        vals[0] = bpl_uid(a->meta_array);
        keys[1] = strdup("NS.objects");
        vals[1] = bpl_array(refs, value->item_count);
        bpl_obj *wrapper = bpl_dict(keys, vals, 2);
        size_t index = wrapper ? arch_push(a, wrapper) : (size_t)-1;
        return index == (size_t)-1 ? NULL : bpl_uid(index);
    }
    if (value->kind == BPL_DICT) {
        size_t n = value->pair_count;
        bpl_obj **key_refs = calloc(n ? n : 1, sizeof(bpl_obj *));
        bpl_obj **val_refs = calloc(n ? n : 1, sizeof(bpl_obj *));
        if (!key_refs || !val_refs) {
            free(key_refs);
            free(val_refs);
            return NULL;
        }
        for (size_t i = 0; i < n; i++) {
            bpl_obj *key = bpl_string(value->keys[i]);
            if (key == NULL) {
                return NULL;
            }
            key_refs[i] = arch_scalar(a, key);
            bpl_free(key);
            val_refs[i] = arch_add(a, value->values[i], depth + 1);
            if (key_refs[i] == NULL || val_refs[i] == NULL) {
                return NULL;
            }
        }
        char **keys = calloc(3, sizeof(char *));
        bpl_obj **vals = calloc(3, sizeof(bpl_obj *));
        if (!keys || !vals) {
            return NULL;
        }
        keys[0] = strdup("$class");
        vals[0] = bpl_uid(a->meta_dict);
        keys[1] = strdup("NS.keys");
        vals[1] = bpl_array(key_refs, n);
        keys[2] = strdup("NS.objects");
        vals[2] = bpl_array(val_refs, n);
        bpl_obj *wrapper = bpl_dict(keys, vals, 3);
        size_t index = wrapper ? arch_push(a, wrapper) : (size_t)-1;
        return index == (size_t)-1 ? NULL : bpl_uid(index);
    }
    return NULL;
}

size_t bpl_arch_encode(bpl_arch *arch, const bpl_obj *root, uint8_t *out, size_t cap) {
    bpl_obj *root_uid = arch_add(arch, root, 0);
    if (root_uid == NULL) {
        return 0;
    }
    bpl_obj *objects = bpl_array(arch->objects, arch->count);
    char **top_keys = calloc(1, sizeof(char *));
    bpl_obj **top_vals = calloc(1, sizeof(bpl_obj *));
    if (objects == NULL || !top_keys || !top_vals) {
        return 0;
    }
    top_keys[0] = strdup("root");
    top_vals[0] = root_uid;
    bpl_obj *top = bpl_dict(top_keys, top_vals, 1);

    char **keys = calloc(4, sizeof(char *));
    bpl_obj **vals = calloc(4, sizeof(bpl_obj *));
    if (!keys || !vals) {
        return 0;
    }
    keys[0] = strdup("$archiver");
    vals[0] = bpl_string("NSKeyedArchiver");
    keys[1] = strdup("$objects");
    vals[1] = objects;
    keys[2] = strdup("$top");
    vals[2] = top;
    keys[3] = strdup("$version");
    vals[3] = bpl_int(100000);
    bpl_obj *archive = bpl_dict(keys, vals, 4);
    if (archive == NULL) {
        return 0;
    }
    /* The $objects array took ownership of the objects. */
    arch->objects = NULL;
    arch->count = 0;
    arch->cap = 0;
    size_t n = bpl_encode(archive, out, cap);
    bpl_free(archive);
    return n;
}

size_t bpl_arch_put(bpl_arch *arch, bpl_obj *obj) { return arch_push(arch, obj); }

size_t bpl_arch_class(bpl_arch *arch, const char *classname) {
    char **keys = calloc(2, sizeof(char *));
    bpl_obj **values = calloc(2, sizeof(bpl_obj *));
    bpl_obj **classes = calloc(2, sizeof(bpl_obj *));
    if (!keys || !values || !classes) {
        free(keys);
        free(values);
        free(classes);
        return (size_t)-1;
    }
    classes[0] = bpl_string(classname);
    classes[1] = bpl_string("NSObject");
    keys[0] = strdup("$classname");
    values[0] = bpl_string(classname);
    keys[1] = strdup("$classes");
    values[1] = bpl_array(classes, 2);
    return arch_push(arch, bpl_dict(keys, values, 2));
}

size_t bpl_arch_encode_root(bpl_arch *arch, size_t root_index, uint8_t *out, size_t cap) {
    if (root_index >= arch->count) {
        return 0;
    }
    bpl_obj *objects = bpl_array(arch->objects, arch->count);
    char **top_keys = calloc(1, sizeof(char *));
    bpl_obj **top_vals = calloc(1, sizeof(bpl_obj *));
    if (objects == NULL || !top_keys || !top_vals) {
        return 0;
    }
    top_keys[0] = strdup("root");
    top_vals[0] = bpl_uid(root_index);
    bpl_obj *top = bpl_dict(top_keys, top_vals, 1);
    char **keys = calloc(4, sizeof(char *));
    bpl_obj **vals = calloc(4, sizeof(bpl_obj *));
    if (!keys || !vals) {
        return 0;
    }
    keys[0] = strdup("$archiver");
    vals[0] = bpl_string("NSKeyedArchiver");
    keys[1] = strdup("$objects");
    vals[1] = objects;
    keys[2] = strdup("$top");
    vals[2] = top;
    keys[3] = strdup("$version");
    vals[3] = bpl_int(100000);
    bpl_obj *archive = bpl_dict(keys, vals, 4);
    if (archive == NULL) {
        return 0;
    }
    arch->objects = NULL;
    arch->count = 0;
    arch->cap = 0;
    size_t n = bpl_encode(archive, out, cap);
    bpl_free(archive);
    return n;
}

void bpl_arch_free(bpl_arch *arch) {
    if (arch == NULL) {
        return;
    }
    for (size_t i = 0; i < arch->count; i++) {
        bpl_free(arch->objects[i]);
    }
    free(arch->objects);
    free(arch);
}

static bpl_value *clone_scalar(const bpl_value *v) {
    bpl_value *out = calloc(1, sizeof(*out));
    if (out == NULL) {
        return NULL;
    }
    out->kind = v->kind;
    out->integer = v->integer;
    out->real = v->real;
    out->boolean = v->boolean;
    if (v->string != NULL) {
        out->string = strdup(v->string);
    }
    if (v->data != NULL) {
        out->data = malloc(v->data_len ? v->data_len : 1);
        if (out->data != NULL) {
            memcpy(out->data, v->data, v->data_len);
            out->data_len = v->data_len;
        }
    }
    return out;
}

static const bpl_value *objects_of(const bpl_value *archive) {
    return bpl_dict_get(archive, "$objects");
}

static const bpl_value *object_at(const bpl_value *objects, uint64_t uid) {
    if (objects == NULL || objects->kind != BPL_ARRAY || uid >= objects->item_count) {
        return NULL;
    }
    return objects->items[uid];
}

static const char *class_name(const bpl_value *archive, const bpl_value *object) {
    const bpl_value *cls = bpl_dict_get(object, "$class");
    if (cls == NULL || cls->kind != BPL_UID) {
        return NULL;
    }
    const bpl_value *meta = object_at(objects_of(archive), cls->uid);
    const bpl_value *name = bpl_dict_get(meta, "$classname");
    return name && name->kind == BPL_STRING ? name->string : NULL;
}

static bpl_value *unarchive_value(const bpl_value *archive, const bpl_value *value, int depth);

static bpl_value *unarchive_uid(const bpl_value *archive, uint64_t uid, int depth) {
    const bpl_value *target = object_at(objects_of(archive), uid);
    if (target == NULL) {
        return NULL;
    }
    return unarchive_value(archive, target, depth + 1);
}

static bpl_value *unarchive_value(const bpl_value *archive, const bpl_value *value, int depth) {
    if (value == NULL || depth > 64) {
        return NULL;
    }
    if (value->kind == BPL_UID) {
        return unarchive_uid(archive, value->uid, depth);
    }
    if (value->kind == BPL_REF) {
        return NULL;
    }
    if (value->kind == BPL_ARRAY) {
        bpl_value *out = calloc(1, sizeof(*out));
        if (out == NULL) {
            return NULL;
        }
        out->kind = BPL_ARRAY;
        out->items = calloc(value->item_count ? value->item_count : 1, sizeof(bpl_value *));
        if (out->items == NULL) {
            free(out);
            return NULL;
        }
        for (size_t i = 0; i < value->item_count; i++) {
            out->items[i] = unarchive_value(archive, value->items[i], depth + 1);
            if (out->items[i] == NULL) {
                bpl_value_free(out);
                return NULL;
            }
            out->item_count = i + 1;
        }
        return out;
    }
    if (value->kind != BPL_DICT) {
        return clone_scalar(value);
    }

    const char *cls = class_name(archive, value);
    if (cls != NULL) {
        const bpl_value *items = bpl_dict_get(value, "NS.objects");
        if (strcmp(cls, "NSArray") == 0 || strcmp(cls, "NSMutableArray") == 0) {
            if (items == NULL || items->kind != BPL_ARRAY) {
                return NULL;
            }
            bpl_value *out = calloc(1, sizeof(*out));
            if (out == NULL) {
                return NULL;
            }
            out->kind = BPL_ARRAY;
            out->items = calloc(items->item_count ? items->item_count : 1, sizeof(bpl_value *));
            if (out->items == NULL) {
                free(out);
                return NULL;
            }
            for (size_t i = 0; i < items->item_count; i++) {
                out->items[i] = unarchive_value(archive, items->items[i], depth + 1);
                if (out->items[i] == NULL) {
                    bpl_value_free(out);
                    return NULL;
                }
                out->item_count = i + 1;
            }
            return out;
        }
        if (strcmp(cls, "NSDictionary") == 0 || strcmp(cls, "NSMutableDictionary") == 0) {
            const bpl_value *keys = bpl_dict_get(value, "NS.keys");
            if (items == NULL || keys == NULL || items->kind != BPL_ARRAY ||
                keys->kind != BPL_ARRAY || keys->item_count != items->item_count) {
                return NULL;
            }
            bpl_value *out = calloc(1, sizeof(*out));
            if (out == NULL) {
                return NULL;
            }
            out->kind = BPL_DICT;
            out->keys = calloc(items->item_count ? items->item_count : 1, sizeof(char *));
            out->values = calloc(items->item_count ? items->item_count : 1, sizeof(bpl_value *));
            if (out->keys == NULL || out->values == NULL) {
                bpl_value_free(out);
                return NULL;
            }
            for (size_t i = 0; i < items->item_count; i++) {
                bpl_value *key = unarchive_value(archive, keys->items[i], depth + 1);
                bpl_value *val = unarchive_value(archive, items->items[i], depth + 1);
                if (key == NULL || key->kind != BPL_STRING || val == NULL) {
                    bpl_value_free(key);
                    bpl_value_free(val);
                    bpl_value_free(out);
                    return NULL;
                }
                out->keys[i] = key->string;
                key->string = NULL;
                bpl_value_free(key);
                out->values[i] = val;
                out->pair_count = i + 1;
            }
            return out;
        }
        if (strcmp(cls, "NSString") == 0 || strcmp(cls, "NSMutableString") == 0) {
            const bpl_value *str = bpl_dict_get(value, "NS.string");
            if (str != NULL && str->kind == BPL_STRING) {
                return clone_scalar(str);
            }
            return NULL;
        }
        if (strcmp(cls, "NSData") == 0 || strcmp(cls, "NSMutableData") == 0) {
            const bpl_value *data = bpl_dict_get(value, "NS.data");
            if (data != NULL && data->kind == BPL_DATA) {
                return clone_scalar(data);
            }
            return NULL;
        }
        if (strcmp(cls, "NSNumber") == 0) {
            const bpl_value *num = bpl_dict_get(value, "NS.number");
            if (num == NULL || num->kind != BPL_INT) {
                num = value;
            }
            bpl_value *out = calloc(1, sizeof(*out));
            if (out == NULL) {
                return NULL;
            }
            out->kind = BPL_INT;
            out->integer = num->kind == BPL_INT ? num->integer : 0;
            return out;
        }
        if (strcmp(cls, "NSNull") == 0) {
            bpl_value *out = calloc(1, sizeof(*out));
            if (out != NULL) {
                out->kind = BPL_NULL;
            }
            return out;
        }
    }

    /* A plain dictionary (or an unknown class): unarchive its values. */
    bpl_value *out = calloc(1, sizeof(*out));
    if (out == NULL) {
        return NULL;
    }
    out->kind = BPL_DICT;
    out->keys = calloc(value->pair_count ? value->pair_count : 1, sizeof(char *));
    out->values = calloc(value->pair_count ? value->pair_count : 1, sizeof(bpl_value *));
    if (out->keys == NULL || out->values == NULL) {
        bpl_value_free(out);
        return NULL;
    }
    for (size_t i = 0; i < value->pair_count; i++) {
        bpl_value *val = unarchive_value(archive, value->values[i], depth + 1);
        if (val == NULL) {
            bpl_value_free(out);
            return NULL;
        }
        out->keys[i] = strdup(value->keys[i]);
        out->values[i] = val;
        out->pair_count = i + 1;
    }
    return out;
}

bpl_value *bpl_unarchive(const bpl_value *archive) {
    bpl_value *root = bpl_archive_root(archive);
    if (root == NULL) {
        return NULL;
    }
    return unarchive_value(archive, root, 0);
}

bpl_value *bpl_archive_root(const bpl_value *archive) {
    if (archive == NULL || archive->kind != BPL_DICT) {
        return NULL;
    }
    const bpl_value *top = bpl_dict_get(archive, "$top");
    const bpl_value *root = top ? bpl_dict_get(top, "root") : NULL;
    if (root == NULL || root->kind != BPL_UID) {
        return NULL;
    }
    /* One indirection: the top object is a real $objects entry. */
    return resolve(NULL, archive, root->uid, 0);
}
