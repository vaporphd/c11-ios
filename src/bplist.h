/*
 * c11-ios — src/bplist.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Minimal binary property list codec. DTX carries NSKeyedArchiver payloads,
 * which are binary plists that may contain UID references. The encoder builds
 * archives (strings, numbers, arrays, dictionaries, UIDs); the decoder resolves
 * object references and exposes UIDs so an archive can be unarchived.
 */

#ifndef C11_IOS_BPLIST_H
#define C11_IOS_BPLIST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct bpl_obj bpl_obj;

bpl_obj *bpl_string(const char *s);
bpl_obj *bpl_int(int64_t value);
bpl_obj *bpl_bool(bool value);
bpl_obj *bpl_data(const void *data, size_t len);
bpl_obj *bpl_uid(uint64_t value);
/* A reference to another object in the same tree; encoded as a UID whose
 * value is the object's assigned index. */
bpl_obj *bpl_ref(bpl_obj *target);
bpl_obj *bpl_array(bpl_obj **items, size_t count);
/* keys and values are borrowed; the object keeps pointers only. */
bpl_obj *bpl_dict(char **keys, bpl_obj **values, size_t count);
void bpl_free(bpl_obj *obj);

/* Returns the encoded size or 0 when out is too small. */
size_t bpl_encode(const bpl_obj *root, uint8_t *out, size_t cap);

/* NSKeyedArchiver archive of a single string, the DTX DISPATCH payload. */
size_t bpl_archive_string(const char *s, uint8_t *out, size_t cap);

typedef enum {
    BPL_NULL,
    BPL_BOOL,
    BPL_INT,
    BPL_REAL,
    BPL_STRING,
    BPL_DATA,
    BPL_UID,
    BPL_REF,
    BPL_ARRAY,
    BPL_DICT,
} bpl_kind;

typedef struct bpl_value bpl_value;

struct bpl_value {
    bpl_kind kind;
    bool boolean;
    int64_t integer;
    double real;
    uint64_t uid;
    struct bpl_obj *ref;
    char *string;
    uint8_t *data;
    size_t data_len;
    bpl_value **items;
    size_t item_count;
    char **keys;
    bpl_value **values;
    size_t pair_count;
};

/* Decodes a binary plist. Returns NULL on error. */
bpl_value *bpl_decode(const uint8_t *buf, size_t len);

/* Follows UID references in an NSKeyedArchiver archive and returns the value
 * the $top root points at. The returned pointer is owned by archive. */
bpl_value *bpl_archive_root(const bpl_value *archive);

/* Builds an NSKeyedArchiver archive from a plain value tree (strings, ints,
 * arrays, dictionaries), adding the class metadata and UIDs. */
typedef struct bpl_arch bpl_arch;
bpl_arch *bpl_arch_new(void);
/* Returns the encoded archive or 0. root is a plain value tree. */
size_t bpl_arch_encode(bpl_arch *arch, const bpl_obj *root, uint8_t *out, size_t cap);

/* Low-level builder for archives with custom classes (AXP): append an object
 * and get its $objects index, add a class meta object, and encode by root
 * index. References are bpl_uid(index) values. */
size_t bpl_arch_put(bpl_arch *arch, bpl_obj *obj);
size_t bpl_arch_class(bpl_arch *arch, const char *classname);
size_t bpl_arch_encode_root(bpl_arch *arch, size_t root_index, uint8_t *out, size_t cap);

void bpl_arch_free(bpl_arch *arch);

/* Interprets an NSKeyedArchiver archive and returns a plain value tree
 * (UIDs resolved, NSArray/NSDictionary/NSString/NSNumber class wrappers
 * unwrapped). The caller owns the result. */
bpl_value *bpl_unarchive(const bpl_value *archive);

/* Dictionary lookup by key; NULL when absent or not a dictionary. */
const bpl_value *bpl_dict_get(const bpl_value *value, const char *key);

void bpl_value_free(bpl_value *value);

#endif /* C11_IOS_BPLIST_H */
