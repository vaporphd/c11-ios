/*
 * c11-ios — src/axp.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * AXP tree walk. The audit inspector gives labels and identifiers but no
 * geometry; remoteAXService answers AccessibilityPlatformTranslation requests
 * whose attribute dictionaries carry axpRect frames. This is a port of
 * iosdrv's internal/axtree to C.
 */

#include "axp.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "bplist.h"
#include "dtx.h"
#include "tunnel.h"

#define AXP_SERVICE "com.apple.accessibility.axAuditDaemon.remoteAXService"
#define AXP_PUSH_SELECTOR "processDataFromRemoteDevice:"
#define AXP_HOST_SELECTOR "processDataFromHost:"

#define AXP_CLIENT_TYPE 2
#define AXP_WALK_BUDGET_MS 5000
#define AXP_MAX_DEPTH 40
#define AXP_MAX_ELEMENTS_DEFAULT 600

/* --------------------------------------------------------------- */
/* Resolved values                                                 */
/* --------------------------------------------------------------- */

typedef enum {
    AXP_NULL,
    AXP_BOOL,
    AXP_INT,
    AXP_REAL,
    AXP_STRING,
    AXP_DATA,
    AXP_RECT,
    AXP_POINT,
    AXP_OBJECT,
    AXP_ARRAY,
    AXP_DICT,
} axp_kind;

typedef struct {
    char *key;
    int64_t integer_key;
    int key_is_int;
    axp_value *value;
} axp_pair;

struct axp_value {
    axp_kind kind;
    int boolean;
    int64_t integer;
    double real;
    char *string;
    uint8_t *data;
    size_t data_len;
    double x, y, w, h;
    int pid;
    uint64_t object_id;
    int is_app;
    axp_value **items;
    size_t item_count;
    axp_pair *pairs;
    size_t pair_count;
};

static axp_value *value_new(axp_kind kind) {
    axp_value *v = calloc(1, sizeof(*v));
    if (v != NULL) {
        v->kind = kind;
    }
    return v;
}

static void value_free(axp_value *v) {
    if (v == NULL) {
        return;
    }
    for (size_t i = 0; i < v->item_count; i++) {
        value_free(v->items[i]);
    }
    free(v->items);
    for (size_t i = 0; i < v->pair_count; i++) {
        free(v->pairs[i].key);
        value_free(v->pairs[i].value);
    }
    free(v->pairs);
    free(v->string);
    free(v->data);
    free(v);
}

static const bpl_value *objects_of(const bpl_value *archive) {
    return bpl_dict_get(archive, "$objects");
}

static const bpl_value *object_at(const bpl_value *archive, uint64_t uid) {
    const bpl_value *objects = objects_of(archive);
    if (objects == NULL || objects->kind != BPL_ARRAY || uid >= objects->item_count) {
        return NULL;
    }
    return objects->items[uid];
}

static const char *class_name(const bpl_value *archive, const bpl_value *object) {
    if (object == NULL || object->kind != BPL_DICT) {
        return NULL;
    }
    const bpl_value *cls = bpl_dict_get(object, "$class");
    if (cls == NULL || cls->kind != BPL_UID) {
        return NULL;
    }
    const bpl_value *meta = object_at(archive, cls->uid);
    const bpl_value *name = meta ? bpl_dict_get(meta, "$classname") : NULL;
    return name != NULL && name->kind == BPL_STRING ? name->string : NULL;
}

static const bpl_value *uid_target(const bpl_value *archive, const bpl_value *value) {
    if (value == NULL) {
        return NULL;
    }
    if (value->kind != BPL_UID) {
        return value;
    }
    return object_at(archive, value->uid);
}

static int64_t value_int(const bpl_value *archive, const bpl_value *value) {
    value = uid_target(archive, value);
    if (value == NULL) {
        return 0;
    }
    switch (value->kind) {
    case BPL_INT:
        return value->integer;
    case BPL_BOOL:
        return value->boolean ? 1 : 0;
    case BPL_REAL:
        return (int64_t)value->real;
    default:
        return 0;
    }
}

static int value_bool(const bpl_value *archive, const bpl_value *value, int fallback) {
    value = uid_target(archive, value);
    if (value == NULL) {
        return fallback;
    }
    if (value->kind == BPL_BOOL) {
        return value->boolean;
    }
    if (value->kind == BPL_INT) {
        return value->integer != 0;
    }
    return fallback;
}

static int parse_numbers(const char *s, double *out, size_t want) {
    size_t count = 0;
    const char *p = s;
    while (count < want && *p != 0) {
        if ((*p >= '0' && *p <= '9') || *p == '-' || *p == '+' || *p == '.') {
            char *end = NULL;
            out[count++] = strtod(p, &end);
            if (end == p) {
                break;
            }
            p = end;
        } else {
            p++;
        }
    }
    return count == want ? 0 : -1;
}

static axp_value *resolve(const bpl_value *archive, const bpl_value *value, int depth);

static axp_value *resolve_uid(const bpl_value *archive, uint64_t uid, int depth) {
    const bpl_value *target = object_at(archive, uid);
    if (target == NULL) {
        return NULL;
    }
    if (target->kind == BPL_STRING && strcmp(target->string, "$null") == 0) {
        return value_new(AXP_NULL);
    }
    return resolve(archive, target, depth + 1);
}

static axp_value *resolve_dict(const bpl_value *archive, const bpl_value *value, int depth) {
    axp_value *out = value_new(AXP_DICT);
    if (out == NULL) {
        return NULL;
    }
    out->pairs = calloc(value->pair_count ? value->pair_count : 1, sizeof(*out->pairs));
    if (out->pairs == NULL) {
        free(out);
        return NULL;
    }
    for (size_t i = 0; i < value->pair_count; i++) {
        axp_pair *pair = &out->pairs[out->pair_count];
        pair->key = strdup(value->keys[i]);
        pair->value = resolve(archive, value->values[i], depth + 1);
        if (pair->key == NULL) {
            value_free(out);
            return NULL;
        }
        out->pair_count++;
    }
    return out;
}

static axp_value *resolve_typed_dict(const bpl_value *archive, const bpl_value *value,
                                     const char *cls, int depth) {
    if (strcmp(cls, "NSDictionary") == 0 || strcmp(cls, "NSMutableDictionary") == 0) {
        const bpl_value *keys = uid_target(archive, bpl_dict_get(value, "NS.keys"));
        const bpl_value *items = uid_target(archive, bpl_dict_get(value, "NS.objects"));
        if (keys == NULL || items == NULL || keys->kind != BPL_ARRAY || items->kind != BPL_ARRAY ||
            keys->item_count != items->item_count) {
            return NULL;
        }
        axp_value *out = value_new(AXP_DICT);
        if (out == NULL) {
            return NULL;
        }
        out->pairs = calloc(items->item_count ? items->item_count : 1, sizeof(*out->pairs));
        if (out->pairs == NULL) {
            free(out);
            return NULL;
        }
        for (size_t i = 0; i < items->item_count; i++) {
            axp_value *key = resolve(archive, keys->items[i], depth + 1);
            axp_value *val = resolve(archive, items->items[i], depth + 1);
            if (key == NULL || val == NULL) {
                value_free(key);
                value_free(val);
                value_free(out);
                return NULL;
            }
            axp_pair *pair = &out->pairs[out->pair_count++];
            if (key->kind == AXP_INT) {
                pair->key_is_int = 1;
                pair->integer_key = key->integer;
            } else if (key->kind == AXP_STRING) {
                pair->key = strdup(key->string);
                if (pair->key == NULL) {
                    value_free(key);
                    value_free(val);
                    value_free(out);
                    return NULL;
                }
            } else {
                pair->key = strdup("");
            }
            pair->value = val;
            value_free(key);
        }
        return out;
    }

    if (strcmp(cls, "NSArray") == 0 || strcmp(cls, "NSMutableArray") == 0 ||
        strcmp(cls, "NSSet") == 0 || strcmp(cls, "NSMutableSet") == 0 ||
        strcmp(cls, "NSOrderedSet") == 0) {
        const bpl_value *items = uid_target(archive, bpl_dict_get(value, "NS.objects"));
        if (items == NULL || items->kind != BPL_ARRAY) {
            return NULL;
        }
        axp_value *out = value_new(AXP_ARRAY);
        if (out == NULL) {
            return NULL;
        }
        out->items = calloc(items->item_count ? items->item_count : 1, sizeof(*out->items));
        if (out->items == NULL) {
            free(out);
            return NULL;
        }
        for (size_t i = 0; i < items->item_count; i++) {
            out->items[i] = resolve(archive, items->items[i], depth + 1);
            if (out->items[i] == NULL) {
                value_free(out);
                return NULL;
            }
            out->item_count++;
        }
        return out;
    }

    if (strcmp(cls, "NSString") == 0 || strcmp(cls, "NSMutableString") == 0) {
        return resolve(archive, bpl_dict_get(value, "NS.string"), depth + 1);
    }
    if (strcmp(cls, "NSAttributedString") == 0 || strcmp(cls, "NSMutableAttributedString") == 0) {
        return resolve(archive, bpl_dict_get(value, "NSString"), depth + 1);
    }
    if (strcmp(cls, "NSData") == 0 || strcmp(cls, "NSMutableData") == 0) {
        return resolve(archive, bpl_dict_get(value, "NS.data"), depth + 1);
    }
    if (strcmp(cls, "NSNumber") == 0) {
        const bpl_value *number = bpl_dict_get(value, "NS.number");
        if (number != NULL) {
            return resolve(archive, number, depth + 1);
        }
        axp_value *out = value_new(AXP_INT);
        return out;
    }
    if (strcmp(cls, "NSNull") == 0) {
        return value_new(AXP_NULL);
    }
    if (strcmp(cls, "NSValue") == 0) {
        const bpl_value *rect = bpl_dict_get(value, "NS.rectval");
        if (rect != NULL) {
            axp_value *text = resolve(archive, rect, depth + 1);
            axp_value *out = value_new(AXP_RECT);
            double nums[4];
            if (out != NULL && text != NULL && text->kind == AXP_STRING &&
                parse_numbers(text->string, nums, 4) == 0) {
                out->x = nums[0];
                out->y = nums[1];
                out->w = nums[2];
                out->h = nums[3];
            }
            value_free(text);
            return out;
        }
        const bpl_value *point = bpl_dict_get(value, "NS.pointval");
        if (point != NULL) {
            axp_value *text = resolve(archive, point, depth + 1);
            axp_value *out = value_new(AXP_POINT);
            double nums[2];
            if (out != NULL && text != NULL && text->kind == AXP_STRING &&
                parse_numbers(text->string, nums, 2) == 0) {
                out->x = nums[0];
                out->y = nums[1];
            }
            value_free(text);
            return out;
        }
        return value_new(AXP_NULL);
    }
    if (strcmp(cls, "AXPTranslationObject") == 0) {
        axp_value *out = value_new(AXP_OBJECT);
        if (out == NULL) {
            return NULL;
        }
        out->pid = (int)value_int(archive, bpl_dict_get(value, "pid"));
        out->object_id = (uint64_t)value_int(archive, bpl_dict_get(value, "objectID"));
        out->is_app = value_bool(archive, bpl_dict_get(value, "isApplicationElement"), 0);
        return out;
    }

    /* Everything else (AXPTranslatorResponse included) keeps its fields; the
     * class name is exposed under "$class" so callers can tell them apart. */
    {
        axp_value *out = value_new(AXP_DICT);
        if (out == NULL) {
            return NULL;
        }
        out->pairs = calloc(value->pair_count + 1, sizeof(*out->pairs));
        if (out->pairs == NULL) {
            free(out);
            return NULL;
        }
        for (size_t i = 0; i < value->pair_count; i++) {
            if (strcmp(value->keys[i], "$class") == 0) {
                continue;
            }
            axp_pair *pair = &out->pairs[out->pair_count];
            pair->key = strdup(value->keys[i]);
            pair->value = resolve(archive, value->values[i], depth + 1);
            if (pair->key == NULL || pair->value == NULL) {
                value_free(out);
                return NULL;
            }
            out->pair_count++;
        }
        axp_pair *pair = &out->pairs[out->pair_count++];
        pair->key = strdup("$class");
        pair->value = value_new(AXP_STRING);
        if (pair->key == NULL || pair->value == NULL) {
            value_free(out);
            return NULL;
        }
        pair->value->string = strdup(cls);
        return out;
    }
}

static axp_value *resolve(const bpl_value *archive, const bpl_value *value, int depth) {
    if (value == NULL || depth > 200) {
        return NULL;
    }
    switch (value->kind) {
    case BPL_UID:
        return resolve_uid(archive, value->uid, depth);
    case BPL_STRING: {
        axp_value *out = value_new(AXP_STRING);
        if (out != NULL) {
            out->string = strdup(value->string);
        }
        return out;
    }
    case BPL_INT: {
        axp_value *out = value_new(AXP_INT);
        if (out != NULL) {
            out->integer = value->integer;
        }
        return out;
    }
    case BPL_BOOL: {
        axp_value *out = value_new(AXP_BOOL);
        if (out != NULL) {
            out->boolean = value->boolean;
        }
        return out;
    }
    case BPL_REAL: {
        axp_value *out = value_new(AXP_REAL);
        if (out != NULL) {
            out->real = value->real;
        }
        return out;
    }
    case BPL_DATA: {
        axp_value *out = value_new(AXP_DATA);
        if (out != NULL) {
            out->data = malloc(value->data_len ? value->data_len : 1);
            if (out->data == NULL) {
                free(out);
                return NULL;
            }
            memcpy(out->data, value->data, value->data_len);
            out->data_len = value->data_len;
        }
        return out;
    }
    case BPL_ARRAY: {
        axp_value *out = value_new(AXP_ARRAY);
        if (out == NULL) {
            return NULL;
        }
        out->items = calloc(value->item_count ? value->item_count : 1, sizeof(*out->items));
        if (out->items == NULL) {
            free(out);
            return NULL;
        }
        for (size_t i = 0; i < value->item_count; i++) {
            out->items[i] = resolve(archive, value->items[i], depth + 1);
            if (out->items[i] == NULL) {
                value_free(out);
                return NULL;
            }
            out->item_count++;
        }
        return out;
    }
    case BPL_DICT: {
        const char *cls = class_name(archive, value);
        if (cls != NULL) {
            return resolve_typed_dict(archive, value, cls, depth);
        }
        return resolve_dict(archive, value, depth);
    }
    default:
        return value_new(AXP_NULL);
    }
}

/* --------------------------------------------------------------- */
/* Response decoding                                               */
/* --------------------------------------------------------------- */

static const axp_value *dict_get(const axp_value *dict, const char *key) {
    if (dict == NULL || dict->kind != AXP_DICT) {
        return NULL;
    }
    for (size_t i = 0; i < dict->pair_count; i++) {
        if (!dict->pairs[i].key_is_int && dict->pairs[i].key != NULL &&
            strcmp(dict->pairs[i].key, key) == 0) {
            return dict->pairs[i].value;
        }
    }
    return NULL;
}

const axp_value *axp_dict_int(const axp_value *dict, int64_t key) {
    if (dict == NULL || dict->kind != AXP_DICT) {
        return NULL;
    }
    for (size_t i = 0; i < dict->pair_count; i++) {
        if (dict->pairs[i].key_is_int && dict->pairs[i].integer_key == key) {
            return dict->pairs[i].value;
        }
    }
    return NULL;
}

static int64_t axp_int_of(const axp_value *value) {
    if (value == NULL) {
        return 0;
    }
    switch (value->kind) {
    case AXP_INT:
        return value->integer;
    case AXP_BOOL:
        return value->boolean ? 1 : 0;
    case AXP_REAL:
        return (int64_t)value->real;
    default:
        return 0;
    }
}

static const char *value_class(const axp_value *dict) {
    const axp_value *cls = dict_get(dict, "$class");
    return cls != NULL && cls->kind == AXP_STRING ? cls->string : NULL;
}

static int decode_archive(const bpl_value *archive, axp_response *out, char *err, size_t errlen) {
    axp_value *root = resolve(archive, bpl_archive_root(archive), 0);
    if (root == NULL) {
        snprintf(err, errlen, "axp: cannot resolve the archive root");
        return -1;
    }
    if (root->kind == AXP_DATA) {
        int rc = axp_decode_response(root->data, root->data_len, out, err, errlen);
        value_free(root);
        return rc;
    }
    if (root->kind != AXP_DICT || value_class(root) == NULL ||
        strcmp(value_class(root), "AXPTranslatorResponse") != 0) {
        snprintf(err, errlen, "axp: archive root is not an AXPTranslatorResponse");
        value_free(root);
        return -1;
    }
    out->root = root;
    out->request_type = (int)axp_int_of(dict_get(root, "associatedRequestType"));
    out->attribute = (int)axp_int_of(dict_get(root, "attribute"));
    out->notification = (int)axp_int_of(dict_get(root, "notification"));
    out->error = (int)axp_int_of(dict_get(root, "error"));
    const axp_value *object = dict_get(root, "associatedTranslationObject");
    if (object != NULL && object->kind == AXP_OBJECT) {
        out->object.pid = object->pid;
        out->object.id = object->object_id;
        out->object.is_app = object->is_app;
    }
    out->result = (axp_value *)dict_get(root, "resultData");
    return 0;
}

int axp_decode_response(const uint8_t *data, size_t len, axp_response *out, char *err,
                        size_t errlen) {
    memset(out, 0, sizeof(*out));
    if (data == NULL || len == 0) {
        snprintf(err, errlen, "axp: empty response");
        return -1;
    }
    bpl_value *archive = bpl_decode(data, len);
    if (archive == NULL) {
        snprintf(err, errlen, "axp: response is not a binary plist");
        return -1;
    }
    int rc = decode_archive(archive, out, err, errlen);
    bpl_value_free(archive);
    return rc;
}

int axp_value_rect(const axp_value *value, double *x, double *y, double *w, double *h) {
    if (value == NULL || value->kind != AXP_RECT) {
        return -1;
    }
    if (x != NULL) {
        *x = value->x;
    }
    if (y != NULL) {
        *y = value->y;
    }
    if (w != NULL) {
        *w = value->w;
    }
    if (h != NULL) {
        *h = value->h;
    }
    return 0;
}

void axp_response_free(axp_response *response) {
    if (response == NULL) {
        return;
    }
    value_free(response->root);
    memset(response, 0, sizeof(*response));
}

/* --------------------------------------------------------------- */
/* Request encoding                                                */
/* --------------------------------------------------------------- */

typedef struct {
    bpl_arch *arch;
    size_t dict_meta;
    size_t array_meta;
} builder;

static size_t put_obj(bpl_arch *arch, bpl_obj *obj) {
    if (obj == NULL) {
        return (size_t)-1;
    }
    size_t index = bpl_arch_put(arch, obj);
    if (index == (size_t)-1) {
        bpl_free(obj);
    }
    return index;
}

static size_t put_int(bpl_arch *arch, int64_t value) { return put_obj(arch, bpl_int(value)); }
static size_t put_bool(bpl_arch *arch, int value) { return put_obj(arch, bpl_bool(value != 0)); }
static size_t put_string(bpl_arch *arch, const char *value) {
    return put_obj(arch, bpl_string(value));
}

/* Adds a dictionary whose values are already-built objects. Plain values stay
 * plain (integers, bools) and only references are UIDs, matching how
 * NSKeyedArchiver writes an AXPTranslatorRequest. */
static size_t put_dict(builder *b, const char **keys, bpl_obj **values, size_t count) {
    char **dict_keys = calloc(count ? count : 1, sizeof(char *));
    bpl_obj **dict_vals = calloc(count ? count : 1, sizeof(bpl_obj *));
    if (dict_keys == NULL || dict_vals == NULL) {
        free(dict_keys);
        free(dict_vals);
        return (size_t)-1;
    }
    for (size_t i = 0; i < count; i++) {
        dict_keys[i] = strdup(keys[i]);
        dict_vals[i] = values[i];
        if (dict_keys[i] == NULL) {
            for (size_t j = 0; j < i; j++) {
                free(dict_keys[j]);
            }
            free(dict_keys);
            free(dict_vals);
            return (size_t)-1;
        }
    }
    return put_obj(b->arch, bpl_dict(dict_keys, dict_vals, count));
}

/* NSDictionary wrapper: $class plus parallel NS.keys / NS.objects arrays. */
static size_t put_nsdict(builder *b, const char **keys, const size_t *value_uids, size_t count) {
    size_t *key_uids = calloc(count ? count : 1, sizeof(size_t));
    bpl_obj **key_refs = calloc(count ? count : 1, sizeof(bpl_obj *));
    bpl_obj **val_refs = calloc(count ? count : 1, sizeof(bpl_obj *));
    if (key_uids == NULL || key_refs == NULL || val_refs == NULL) {
        free(key_uids);
        free(key_refs);
        free(val_refs);
        return (size_t)-1;
    }
    for (size_t i = 0; i < count; i++) {
        key_uids[i] = put_string(b->arch, keys[i]);
        key_refs[i] = bpl_uid(key_uids[i]);
        val_refs[i] = bpl_uid(value_uids[i]);
        if (key_uids[i] == (size_t)-1 || key_refs[i] == NULL || val_refs[i] == NULL) {
            free(key_uids);
            free(key_refs);
            free(val_refs);
            return (size_t)-1;
        }
    }
    free(key_uids);
    char **dict_keys = calloc(3, sizeof(char *));
    bpl_obj **dict_vals = calloc(3, sizeof(bpl_obj *));
    if (dict_keys == NULL || dict_vals == NULL) {
        free(dict_keys);
        free(dict_vals);
        return (size_t)-1;
    }
    dict_keys[0] = strdup("$class");
    dict_vals[0] = bpl_uid(b->dict_meta);
    dict_keys[1] = strdup("NS.keys");
    dict_vals[1] = bpl_array(key_refs, count);
    dict_keys[2] = strdup("NS.objects");
    dict_vals[2] = bpl_array(val_refs, count);
    return put_obj(b->arch, bpl_dict(dict_keys, dict_vals, 3));
}

static size_t put_nsarray(builder *b, const size_t *uids, size_t count) {
    bpl_obj **refs = calloc(count ? count : 1, sizeof(bpl_obj *));
    if (refs == NULL) {
        return (size_t)-1;
    }
    for (size_t i = 0; i < count; i++) {
        refs[i] = bpl_uid(uids[i]);
        if (refs[i] == NULL) {
            free(refs);
            return (size_t)-1;
        }
    }
    char **dict_keys = calloc(2, sizeof(char *));
    bpl_obj **dict_vals = calloc(2, sizeof(bpl_obj *));
    if (dict_keys == NULL || dict_vals == NULL) {
        free(dict_keys);
        free(dict_vals);
        return (size_t)-1;
    }
    dict_keys[0] = strdup("$class");
    dict_vals[0] = bpl_uid(b->array_meta);
    dict_keys[1] = strdup("NS.objects");
    dict_vals[1] = bpl_array(refs, count);
    return put_obj(b->arch, bpl_dict(dict_keys, dict_vals, 2));
}

size_t axp_build_request(const axp_request *request, uint8_t *out, size_t cap) {
    builder b = {0};
    b.arch = bpl_arch_new();
    if (b.arch == NULL) {
        return 0;
    }
    size_t request_class = bpl_arch_class(b.arch, "AXPTranslatorRequest");
    size_t object_class = (size_t)-1;
    size_t dict_class = bpl_arch_class(b.arch, "NSDictionary");
    size_t array_class = bpl_arch_class(b.arch, "NSArray");
    if (request_class == (size_t)-1 || dict_class == (size_t)-1 || array_class == (size_t)-1) {
        bpl_arch_free(b.arch);
        return 0;
    }
    b.dict_meta = dict_class;
    b.array_meta = array_class;

    size_t translation = 0; /* $null */
    if (request->object != NULL) {
        object_class = bpl_arch_class(b.arch, "AXPTranslationObject");
        size_t object_id = put_int(b.arch, (int64_t)request->object->id);
        size_t pid = put_int(b.arch, request->object->pid);
        size_t is_app = put_bool(b.arch, request->object->is_app);
        if (object_class == (size_t)-1 || object_id == (size_t)-1 || pid == (size_t)-1 ||
            is_app == (size_t)-1) {
            bpl_arch_free(b.arch);
            return 0;
        }
        const char *keys[] = {"$class", "bridgeDelegateToken", "didPopuldateAppInfo",
                              "isApplicationElement", "objectID", "pid", "rawElementData"};
        bpl_obj *values[] = {bpl_uid(object_class), bpl_uid(0), bpl_bool(0),
                             bpl_bool(request->object->is_app), bpl_uid(object_id),
                             bpl_int(request->object->pid), bpl_uid(0)};
        translation = put_dict(&b, keys, values, 7);
        if (translation == (size_t)-1) {
            bpl_arch_free(b.arch);
            return 0;
        }
    }

    size_t parameters = 0; /* $null */
    if (request->attributes != NULL && request->attribute_count > 0) {
        size_t *attr_uids = calloc(request->attribute_count, sizeof(size_t));
        if (attr_uids == NULL) {
            bpl_arch_free(b.arch);
            return 0;
        }
        for (size_t i = 0; i < request->attribute_count; i++) {
            attr_uids[i] = put_int(b.arch, request->attributes[i]);
            if (attr_uids[i] == (size_t)-1) {
                free(attr_uids);
                bpl_arch_free(b.arch);
                return 0;
            }
        }
        size_t array = put_nsarray(&b, attr_uids, request->attribute_count);
        free(attr_uids);
        if (array == (size_t)-1) {
            bpl_arch_free(b.arch);
            return 0;
        }
        const char *keys[] = {"attributes"};
        size_t uids[] = {array};
        parameters = put_nsdict(&b, keys, uids, 1);
        if (parameters == (size_t)-1) {
            bpl_arch_free(b.arch);
            return 0;
        }
    }

    const char *keys[] = {"requestType", "attributeType", "actionType", "clientType",
                          "translation", "parameters", "$class"};
    bpl_obj *values[] = {bpl_int(request->type), bpl_int(request->attribute), bpl_int(0),
                         bpl_int(request->client_type), bpl_uid(translation),
                         bpl_uid(parameters), bpl_uid(request_class)};
    size_t root = put_dict(&b, keys, values, 7);
    if (root == (size_t)-1) {
        bpl_arch_free(b.arch);
        return 0;
    }
    size_t n = bpl_arch_encode_root(b.arch, root, out, cap);
    bpl_arch_free(b.arch);
    return n;
}

/* --------------------------------------------------------------- */
/* Walking the tree                                                */
/* --------------------------------------------------------------- */

static const char *axp_string_of(const axp_value *value) {
    if (value == NULL) {
        return NULL;
    }
    if (value->kind == AXP_STRING) {
        return value->string;
    }
    return NULL;
}

static void copy_field(char **dst, const axp_value *value) {
    const char *text = axp_string_of(value);
    if (text != NULL) {
        *dst = strdup(text);
    }
}

static const char *role_name(int automation, int axrole, int is_app) {
    static const char *xcui[] = {
        "Any",         "Other",        "Application", "Group",       "Window",
        "Sheet",       "Drawer",       "Alert",       "Dialog",      "Button",
        "RadioButton", "RadioGroup",   "CheckBox",    "DisclosureTriangle",
        "PopUpButton", "ComboBox",     "MenuButton",  "ToolbarButton",
        "Popover",     "Keyboard",     "Key",         "NavigationBar",
        "TabBar",      "TabGroup",     "Toolbar",     "StatusBar",   "Table",
        "TableRow",    "TableColumn",  "Outline",     "OutlineRow",  "Browser",
        "CollectionView", "Slider",    "PageIndicator", "ProgressIndicator",
        "ActivityIndicator", "SegmentedControl", "Picker", "PickerWheel",
        "Switch",      "Toggle",       "Link",        "Image",       "Icon",
        "SearchField", "ScrollView",   "ScrollBar",   "StaticText",  "TextField",
        "SecureTextField", "DatePicker", "TextView",  "Menu",        "MenuItem",
        "MenuBar",     "MenuBarItem",  "Map",         "WebView",     "IncrementArrow",
        "DecrementArrow", "Timeline",  "RatingIndicator", "ValueIndicator",
        "SplitGroup",  "Splitter",     "RelevanceIndicator", "ColorWell",
        "HelpTag",     "Matte",        "DockItem",    "Ruler",       "RulerMarker",
        "Grid",        "LevelIndicator", "Cell",      "LayoutArea",  "LayoutItem",
        "Handle",      "Stepper",      "Tab",         "TouchBar",    "StatusItem",
    };
    static const char *axroles[] = {NULL,     "Application", "Button",   "Switch",
                                    "Other",  NULL,          "StaticText", "Image",
                                    NULL,     "Tab",         NULL,       NULL,
                                    NULL,     "Slider",      "StaticText", "TextField"};
    if (is_app) {
        return "Application";
    }
    if (automation > 0 && (size_t)automation < sizeof(xcui) / sizeof(xcui[0])) {
        return xcui[automation];
    }
    if (axrole > 0 && (size_t)axrole < sizeof(axroles) / sizeof(axroles[0])) {
        return axroles[axrole];
    }
    return NULL;
}

static int send_request(dtx_conn *dtx, const axp_request *request, char *err, size_t errlen) {
    uint8_t payload[16384];
    size_t n = axp_build_request(request, payload, sizeof(payload));
    if (n == 0) {
        snprintf(err, errlen, "axp: cannot encode request type %d", request->type);
        return -1;
    }
    /* DTX arguments are archived objects, so the request archive travels as
     * the root NSData of an outer archive. */
    uint8_t wrapped[32768];
    bpl_obj *inner = bpl_data(payload, n);
    bpl_arch *arch = bpl_arch_new();
    size_t wrapped_len = arch ? bpl_arch_encode(arch, inner, wrapped, sizeof(wrapped)) : 0;
    bpl_arch_free(arch);
    bpl_free(inner);
    if (wrapped_len == 0) {
        snprintf(err, errlen, "axp: cannot wrap request type %d", request->type);
        return -1;
    }
    dtx_arg arg = {.kind = DTX_ARG_BYTES, .bytes = wrapped, .bytes_len = wrapped_len};
    return dtx_send(dtx, 0, AXP_HOST_SELECTOR, &arg, 1, err, errlen);
}

/* Waits for the answer to one request type, skipping tree pushes and
 * notifications. */
static int wait_response(dtx_conn *dtx, int request_type, axp_response *out, char *err,
                         size_t errlen) {
    for (;;) {
        uint8_t *raw = NULL;
        size_t len = 0;
        if (dtx_wait_event_raw(dtx, AXP_PUSH_SELECTOR, &raw, &len, err, errlen) != 0) {
            return -1;
        }
        axp_response response;
        if (axp_decode_response(raw, len, &response, err, errlen) != 0) {
            free(raw);
            continue;
        }
        free(raw);
        if (response.notification != 0) {
            axp_response_free(&response);
            continue;
        }
        if (response.request_type != request_type) {
            axp_response_free(&response);
            continue;
        }
        *out = response;
        return 0;
    }
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void free_element(axp_element *element) {
    free(element->label);
    free(element->value);
    free(element->value_desc);
    free(element->identifier);
    free(element->role);
}

void axp_tree_free(axp_tree *tree) {
    if (tree == NULL) {
        return;
    }
    for (size_t i = 0; i < tree->count; i++) {
        free_element(&tree->items[i]);
    }
    free(tree->items);
    tree->items = NULL;
    tree->count = 0;
}

static int append_element(axp_tree *tree, size_t *cap, const axp_element *element) {
    if (tree->count == *cap) {
        size_t next = *cap ? *cap * 2 : 64;
        axp_element *grown = realloc(tree->items, next * sizeof(*grown));
        if (grown == NULL) {
            return -1;
        }
        tree->items = grown;
        *cap = next;
    }
    tree->items[tree->count++] = *element;
    return 0;
}

/* Reads one attribute dictionary into an element and returns its children. */
static int element_from(dtx_conn *dtx, const axp_object *object, int parent, int depth,
                        axp_element *element, axp_object *children, size_t child_cap,
                        size_t *child_count_out, char *err, size_t errlen) {
    static const int walk_attributes[] = {
        AXP_ATTR_CHILDREN,        AXP_ATTR_NAVIGATION_ORDER, AXP_ATTR_FRAME,
        AXP_ATTR_LABEL,           AXP_ATTR_VALUE,            AXP_ATTR_IDENTIFIER,
        AXP_ATTR_AUTOMATION_TYPE, AXP_ATTR_IS_ENABLED,       AXP_ATTR_IS_ELEMENT,
        AXP_ATTR_ROLE,            AXP_ATTR_VALUE_DESC,
    };
    axp_request request = {
        .type = AXP_REQUEST_ATTRIBUTES,
        .client_type = AXP_CLIENT_TYPE,
        .object = object,
        .attributes = walk_attributes,
        .attribute_count = sizeof(walk_attributes) / sizeof(walk_attributes[0]),
    };
    if (send_request(dtx, &request, err, errlen) != 0) {
        return -1;
    }
    axp_response response;
    if (wait_response(dtx, AXP_REQUEST_ATTRIBUTES, &response, err, errlen) != 0) {
        return -1;
    }

    memset(element, 0, sizeof(*element));
    element->parent = parent;
    element->depth = depth;
    element->enabled = 1;
    element->is_app = object->is_app;
    element->pid = object->pid;
    element->object_id = object->id;

    const axp_value *attributes = response.result;
    copy_field(&element->label, axp_dict_int(attributes, AXP_ATTR_LABEL));
    if (element->label == NULL) {
        copy_field(&element->label, axp_dict_int(attributes, AXP_ATTR_ATTRIBUTED_LABEL));
    }
    copy_field(&element->value, axp_dict_int(attributes, AXP_ATTR_VALUE));
    copy_field(&element->value_desc, axp_dict_int(attributes, AXP_ATTR_VALUE_DESC));
    copy_field(&element->identifier, axp_dict_int(attributes, AXP_ATTR_IDENTIFIER));

    /* Some apps carry the value in the identifier ("Name;value:144"). */
    if (element->identifier != NULL) {
        char *marker = strstr(element->identifier, ";value:");
        if (marker != NULL && marker != element->identifier) {
            *marker = 0;
            if (element->value == NULL) {
                element->value = strdup(marker + 7);
            }
        }
    }

    const axp_value *frame = axp_dict_int(attributes, AXP_ATTR_FRAME);
    if (frame != NULL && frame->kind == AXP_RECT) {
        element->has_frame = 1;
        element->x = frame->x;
        element->y = frame->y;
        element->w = frame->w;
        element->h = frame->h;
    }

    const axp_value *enabled = axp_dict_int(attributes, AXP_ATTR_IS_ENABLED);
    if (enabled != NULL && enabled->kind == AXP_BOOL) {
        element->enabled = enabled->boolean;
    }

    int automation = 0;
    int axrole = 0;
    const axp_value *automation_value = axp_dict_int(attributes, AXP_ATTR_AUTOMATION_TYPE);
    if (automation_value != NULL && automation_value->kind == AXP_INT) {
        automation = (int)automation_value->integer;
    }
    const axp_value *role_value = axp_dict_int(attributes, AXP_ATTR_ROLE);
    if (role_value != NULL && role_value->kind == AXP_INT) {
        axrole = (int)role_value->integer;
    }
    const char *role = role_name(automation, axrole, object->is_app);
    if (role != NULL) {
        element->role = strdup(role);
    }

    const axp_value *list = axp_dict_int(attributes, AXP_ATTR_NAVIGATION_ORDER);
    if (list == NULL || list->kind != AXP_ARRAY || list->item_count == 0) {
        list = axp_dict_int(attributes, AXP_ATTR_CHILDREN);
    }
    size_t child_count = 0;
    if (list != NULL && list->kind == AXP_ARRAY) {
        for (size_t i = 0; i < list->item_count && child_count < child_cap; i++) {
            if (list->items[i]->kind == AXP_OBJECT) {
                children[child_count].pid = list->items[i]->pid;
                children[child_count].id = list->items[i]->object_id;
                children[child_count].is_app = list->items[i]->is_app;
                child_count++;
            }
        }
    }
    element->children = (int)child_count;
    *child_count_out = child_count;
    axp_response_free(&response);
    return 0;
}

struct axp_session {
    tunnel_session tunnel;
    dtx_conn *dtx;
    int primed;
};

/* The phone answers only a client that needs accessibility, and then pushes
 * the screen's tree after every change. */
static int subscribe_accessibility(dtx_conn *dtx, char *err, size_t errlen) {
    uint8_t subscribe[1024];
    bpl_obj *needs = bpl_bool(1);
    bpl_arch *subscriber = bpl_arch_new();
    size_t subscribe_len =
        subscriber ? bpl_arch_encode(subscriber, needs, subscribe, sizeof(subscribe)) : 0;
    bpl_arch_free(subscriber);
    bpl_free(needs);
    if (subscribe_len == 0) {
        snprintf(err, errlen, "axp: cannot encode clientNeedsAccessibility:");
        return -1;
    }
    dtx_arg arg = {.kind = DTX_ARG_BYTES, .bytes = subscribe, .bytes_len = subscribe_len};
    return dtx_send(dtx, 0, "clientNeedsAccessibility:", &arg, 1, err, errlen);
}

axp_session *axp_session_open(const char *udid, char *err, size_t errlen) {
    axp_session *session = calloc(1, sizeof(*session));
    if (session == NULL) {
        snprintf(err, errlen, "out of memory");
        return NULL;
    }
    if (tunnel_open(udid, &session->tunnel, err, errlen) != 0) {
        free(session);
        return NULL;
    }
    uint32_t port = rsd_service_port(&session->tunnel.rsd, AXP_SERVICE);
    if (port == 0) {
        snprintf(err, errlen, "%s is not offered", AXP_SERVICE);
        tunnel_close(&session->tunnel);
        free(session);
        return NULL;
    }
    session->dtx = dtx_connect(session->tunnel.ip, (int)port, 0, err, errlen);
    if (session->dtx == NULL) {
        tunnel_close(&session->tunnel);
        free(session);
        return NULL;
    }
    if (subscribe_accessibility(session->dtx, err, errlen) != 0) {
        dtx_close(session->dtx);
        tunnel_close(&session->tunnel);
        free(session);
        return NULL;
    }
    return session;
}

void axp_session_close(axp_session *session) {
    if (session == NULL) {
        return;
    }
    dtx_close(session->dtx);
    tunnel_close(&session->tunnel);
    free(session);
}

int axp_session_walk(axp_session *session, size_t max_elements, axp_tree *out, char *err,
                     size_t errlen) {
    memset(out, 0, sizeof(*out));
    if (session == NULL || session->dtx == NULL) {
        snprintf(err, errlen, "axp: no session");
        return -1;
    }
    if (max_elements == 0) {
        max_elements = AXP_MAX_ELEMENTS_DEFAULT;
    }
    dtx_conn *dtx = session->dtx;

    /* The first walk waits for the subscription's tree push. Some iOS builds
     * drop a request that arrives before that. */
    if (!session->primed) {
        axp_response first_push = {0};
        if (wait_response(dtx, AXP_REQUEST_TREE_DUMP, &first_push, err, errlen) == 0) {
            axp_response_free(&first_push);
        }
        session->primed = 1;
    }

    int rc = -1;
    size_t capacity = 0;
    axp_request app_request = {.type = AXP_REQUEST_FRONTMOST_APP, .client_type = AXP_CLIENT_TYPE};
    if (send_request(dtx, &app_request, err, errlen) != 0) {
        goto done;
    }
    axp_response app_response;
    if (wait_response(dtx, AXP_REQUEST_FRONTMOST_APP, &app_response, err, errlen) != 0) {
        goto done;
    }
    if (app_response.result == NULL || app_response.result->kind != AXP_OBJECT) {
        snprintf(err, errlen, "axp: the frontmost app answer carried no element");
        axp_response_free(&app_response);
        goto done;
    }
    axp_object app = {.pid = app_response.result->pid,
                      .id = app_response.result->object_id,
                      .is_app = app_response.result->is_app};
    axp_response_free(&app_response);

    typedef struct {
        axp_object object;
        int parent;
        int depth;
    } item;
    size_t stack_cap = 256;
    size_t stack_len = 0;
    item *stack = calloc(stack_cap, sizeof(*stack));
    if (stack == NULL) {
        snprintf(err, errlen, "out of memory");
        goto done;
    }
    stack[stack_len++] = (item){app, -1, 0};
    int64_t deadline = now_ms() + AXP_WALK_BUDGET_MS;
    axp_object *children = calloc(512, sizeof(*children));
    if (children == NULL) {
        free(stack);
        snprintf(err, errlen, "out of memory");
        goto done;
    }

    while (stack_len > 0) {
        if (out->count >= max_elements || now_ms() > deadline) {
            break;
        }
        item current = stack[--stack_len];
        if (current.depth > AXP_MAX_DEPTH) {
            continue;
        }
        axp_element element = {0};
        size_t child_count = 0;
        if (element_from(dtx, &current.object, current.parent, current.depth, &element, children,
                         512, &child_count, err, errlen) != 0) {
            free_element(&element);
            break;
        }
        if (append_element(out, &capacity, &element) != 0) {
            free_element(&element);
            snprintf(err, errlen, "out of memory");
            break;
        }
        int index = (int)(out->count - 1);
        if (stack_len + child_count > stack_cap) {
            size_t next = stack_cap * 2;
            while (next < stack_len + child_count) {
                next *= 2;
            }
            item *grown = realloc(stack, next * sizeof(*grown));
            if (grown == NULL) {
                break;
            }
            stack = grown;
            stack_cap = next;
        }
        for (size_t i = child_count; i > 0; i--) {
            stack[stack_len++] = (item){children[i - 1], index, current.depth + 1};
        }
    }
    free(children);
    free(stack);
    if (out->count > 0) {
        rc = 0;
    } else if (err[0] == 0) {
        snprintf(err, errlen, "axp: the walk returned no elements");
    }

done:
    if (rc != 0) {
        axp_tree_free(out);
    }
    return rc;
}

int axp_walk(const char *udid, size_t max_elements, axp_tree *out, char *err, size_t errlen) {
    axp_session *session = axp_session_open(udid, err, errlen);
    if (session == NULL) {
        return -1;
    }
    int rc = axp_session_walk(session, max_elements, out, err, errlen);
    axp_session_close(session);
    return rc;
}
