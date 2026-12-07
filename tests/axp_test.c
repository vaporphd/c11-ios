/*
 * c11-ios — tests/axp_test.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Reference vectors for AXP request archives and response decoding.
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "axp.h"
#include "bplist.h"

static int failures;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, \
                    #cond);                                               \
            failures++;                                                   \
        }                                                                 \
    } while (0)

static size_t put(bpl_arch *arch, bpl_obj *obj) { return bpl_arch_put(arch, obj); }

static size_t put_int(bpl_arch *arch, int64_t value) { return put(arch, bpl_int(value)); }

static size_t put_str(bpl_arch *arch, const char *value) { return put(arch, bpl_string(value)); }

static size_t put_uid(bpl_arch *arch, size_t index) { return put(arch, bpl_uid(index)); }

/* {"$class": meta, key: uid...} */
static size_t put_class_dict(bpl_arch *arch, size_t meta, const char **keys, const size_t *uids,
                             size_t count) {
    char **dict_keys = calloc(count + 1, sizeof(char *));
    bpl_obj **dict_vals = calloc(count + 1, sizeof(bpl_obj *));
    dict_keys[0] = strdup("$class");
    dict_vals[0] = bpl_uid(meta);
    for (size_t i = 0; i < count; i++) {
        dict_keys[i + 1] = strdup(keys[i]);
        dict_vals[i + 1] = bpl_uid(uids[i]);
    }
    return put(arch, bpl_dict(dict_keys, dict_vals, count + 1));
}

static void test_request_archive(void) {
    axp_object object = {.pid = 4242, .id = 0x1234, .is_app = 0};
    int attrs[] = {AXP_ATTR_FRAME, AXP_ATTR_LABEL};
    axp_request request = {
        .type = AXP_REQUEST_ATTRIBUTES,
        .client_type = 2,
        .object = &object,
        .attributes = attrs,
        .attribute_count = 2,
    };
    uint8_t buf[8192];
    size_t n = axp_build_request(&request, buf, sizeof(buf));
    CHECK(n > 0);

    bpl_value *archive = bpl_decode(buf, n);
    CHECK(archive != NULL);
    const bpl_value *objects = bpl_dict_get(archive, "$objects");
    CHECK(objects != NULL && objects->kind == BPL_ARRAY);
    bpl_value *root = bpl_archive_root(archive);
    CHECK(root != NULL && root->kind == BPL_DICT);
    if (root == NULL || objects == NULL) {
        bpl_value_free(archive);
        return;
    }
    /* Plain values stay plain; only references are UIDs, as NSKeyedArchiver
     * writes an AXPTranslatorRequest. */
    const bpl_value *type = bpl_dict_get(root, "requestType");
    CHECK(type != NULL && type->kind == BPL_INT && type->integer == AXP_REQUEST_ATTRIBUTES);
    const bpl_value *client = bpl_dict_get(root, "clientType");
    CHECK(client != NULL && client->kind == BPL_INT && client->integer == 2);
    const bpl_value *class_uid = bpl_dict_get(root, "$class");
    CHECK(class_uid != NULL && class_uid->kind == BPL_UID);
    CHECK(class_uid->uid < objects->item_count);
    const bpl_value *translation_uid = bpl_dict_get(root, "translation");
    CHECK(translation_uid != NULL && translation_uid->kind == BPL_UID);
    const bpl_value *translation = objects->items[translation_uid->uid];
    CHECK(translation != NULL && translation->kind == BPL_DICT);
    const bpl_value *pid = bpl_dict_get(translation, "pid");
    CHECK(pid != NULL && pid->kind == BPL_INT && pid->integer == 4242);
    const bpl_value *is_app = bpl_dict_get(translation, "isApplicationElement");
    CHECK(is_app != NULL && is_app->kind == BPL_BOOL && !is_app->boolean);
    const bpl_value *oid_uid = bpl_dict_get(translation, "objectID");
    CHECK(oid_uid != NULL && oid_uid->kind == BPL_UID);
    const bpl_value *oid = objects->items[oid_uid->uid];
    CHECK(oid != NULL && oid->kind == BPL_INT && (uint64_t)oid->integer == 0x1234);

    const bpl_value *meta = objects->items[class_uid->uid];
    const bpl_value *classname = bpl_dict_get(meta, "$classname");
    CHECK(classname != NULL && classname->kind == BPL_STRING);
    CHECK(strcmp(classname->string, "AXPTranslatorRequest") == 0);
    bpl_value_free(archive);
}

static void test_response_decode(void) {
    bpl_arch *arch = bpl_arch_new();
    CHECK(arch != NULL);
    size_t response_class = bpl_arch_class(arch, "AXPTranslatorResponse");
    size_t dict_class = bpl_arch_class(arch, "NSDictionary");
    size_t value_class = bpl_arch_class(arch, "NSValue");
    CHECK(response_class != (size_t)-1 && dict_class != (size_t)-1 &&
          value_class != (size_t)-1);

    size_t request_type = put_int(arch, 5);
    size_t rect_text = put_str(arch, "{{10, 20}, {30, 40}}");
    const char *value_keys[] = {"NS.rectval"};
    size_t value_uids[] = {rect_text};
    size_t rect = put_class_dict(arch, value_class, value_keys, value_uids, 1);
    size_t attr_key = put_int(arch, AXP_ATTR_FRAME);

    char **dict_keys = calloc(3, sizeof(char *));
    bpl_obj **dict_vals = calloc(3, sizeof(bpl_obj *));
    dict_keys[0] = strdup("$class");
    dict_vals[0] = bpl_uid(dict_class);
    dict_keys[1] = strdup("NS.keys");
    bpl_obj **krefs = calloc(1, sizeof(bpl_obj *));
    krefs[0] = bpl_uid(attr_key);
    dict_vals[1] = bpl_array(krefs, 1);
    dict_keys[2] = strdup("NS.objects");
    bpl_obj **orefs = calloc(1, sizeof(bpl_obj *));
    orefs[0] = bpl_uid(rect);
    dict_vals[2] = bpl_array(orefs, 1);
    size_t attrs = put(arch, bpl_dict(dict_keys, dict_vals, 3));

    const char *root_keys[] = {"associatedRequestType", "resultData"};
    size_t root_uids[] = {request_type, attrs};
    size_t root = put_class_dict(arch, response_class, root_keys, root_uids, 2);

    uint8_t buf[16384];
    size_t n = bpl_arch_encode_root(arch, root, buf, sizeof(buf));
    bpl_arch_free(arch);
    CHECK(n > 0);

    char err[256] = {0};
    axp_response response;
    int drc = axp_decode_response(buf, n, &response, err, sizeof(err));
    CHECK(drc == 0);
    if (drc != 0) {
        fprintf(stderr, "decode error: %s\n", err);
    }
    CHECK(response.request_type == 5);
    CHECK(response.result != NULL);
    const axp_value *frame = axp_dict_int(response.result, AXP_ATTR_FRAME);
    double x = 0, y = 0, w = 0, h = 0;
    CHECK(axp_value_rect(frame, &x, &y, &w, &h) == 0);
    CHECK(fabs(x - 10) < 0.01 && fabs(y - 20) < 0.01);
    CHECK(fabs(w - 30) < 0.01 && fabs(h - 40) < 0.01);
    axp_response_free(&response);

    axp_response bogus;
    CHECK(axp_decode_response((const uint8_t *)"nope", 4, &bogus, err, sizeof(err)) != 0);
}

int main(void) {
    test_request_archive();
    test_response_decode();
    if (failures == 0) {
        printf("axp ok\n");
        return 0;
    }
    return 1;
}
