/*
 * c11-ios — src/ax.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include "ax.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bplist.h"
#include "dtx.h"
#include "tunnel.h"

#define AX_SHIM "com.apple.accessibility.axAuditDaemon.remoteserver.shim.remote"
#define FOCUS_EVENT "hostInspectorCurrentElementChanged:"

/* {"ObjectType":"passthrough","Value":X} carries the real value. */
static const bpl_value *unwrap(const bpl_value *v) {
    while (v != NULL && v->kind == BPL_DICT && v->pair_count == 2) {
        const bpl_value *type = bpl_dict_get(v, "ObjectType");
        const bpl_value *value = bpl_dict_get(v, "Value");
        if (type != NULL && type->kind == BPL_STRING && strcmp(type->string, "passthrough") == 0) {
            v = value;
        } else {
            break;
        }
    }
    return v;
}

static const bpl_value *find_value(const bpl_value *v, const char *key, int depth) {
    if (v == NULL || depth > 16) {
        return NULL;
    }
    v = unwrap(v);
    if (v->kind == BPL_DICT) {
        const bpl_value *direct = bpl_dict_get(v, key);
        if (direct != NULL) {
            return unwrap(direct);
        }
        for (size_t i = 0; i < v->pair_count; i++) {
            const bpl_value *found = find_value(v->values[i], key, depth + 1);
            if (found != NULL) {
                return found;
            }
        }
    } else if (v->kind == BPL_ARRAY) {
        for (size_t i = 0; i < v->item_count; i++) {
            const bpl_value *found = find_value(v->items[i], key, depth + 1);
            if (found != NULL) {
                return found;
            }
        }
    }
    return NULL;
}

static char *find_string_copy(const bpl_value *v, const char *key) {
    const bpl_value *found = find_value(v, key, 0);
    return found != NULL && found->kind == BPL_STRING ? strdup(found->string) : NULL;
}

static const char *extract_string(const bpl_value *v, int depth) {
    if (v == NULL || depth > 8) {
        return NULL;
    }
    v = unwrap(v);
    if (v->kind == BPL_STRING) {
        return v->string;
    }
    if (v->kind == BPL_DICT) {
        const bpl_value *value = bpl_dict_get(v, "Value");
        if (value != NULL) {
            const char *found = extract_string(value, depth + 1);
            if (found != NULL) {
                return found;
            }
        }
        for (size_t i = 0; i < v->pair_count; i++) {
            const char *found = extract_string(v->values[i], depth + 1);
            if (found != NULL) {
                return found;
            }
        }
    } else if (v->kind == BPL_ARRAY) {
        for (size_t i = 0; i < v->item_count; i++) {
            const char *found = extract_string(v->items[i], depth + 1);
            if (found != NULL) {
                return found;
            }
        }
    }
    return NULL;
}

static bpl_obj *passthrough(bpl_obj *value) {
    char **keys = calloc(2, sizeof(char *));
    bpl_obj **vals = calloc(2, sizeof(bpl_obj *));
    if (keys == NULL || vals == NULL) {
        free(keys);
        free(vals);
        return NULL;
    }
    keys[0] = strdup("ObjectType");
    vals[0] = bpl_string("passthrough");
    keys[1] = strdup("Value");
    vals[1] = value;
    return bpl_dict(keys, vals, 2);
}

static bpl_obj *wrapped_object(const char *type, const char *field, bpl_obj *value) {
    char **inner_keys = calloc(2, sizeof(char *));
    bpl_obj **inner_vals = calloc(2, sizeof(bpl_obj *));
    char **field_keys = calloc(1, sizeof(char *));
    bpl_obj **field_vals = calloc(1, sizeof(bpl_obj *));
    char **outer_keys = calloc(2, sizeof(char *));
    bpl_obj **outer_vals = calloc(2, sizeof(bpl_obj *));
    if (!inner_keys || !inner_vals || !field_keys || !field_vals || !outer_keys || !outer_vals) {
        return NULL;
    }
    field_keys[0] = strdup(field);
    field_vals[0] = passthrough(value);
    inner_keys[0] = strdup("ObjectType");
    inner_vals[0] = bpl_string("passthrough");
    inner_keys[1] = strdup("Value");
    inner_vals[1] = bpl_dict(field_keys, field_vals, 1);
    outer_keys[0] = strdup("ObjectType");
    outer_vals[0] = bpl_string(type);
    outer_keys[1] = strdup("Value");
    outer_vals[1] = bpl_dict(inner_keys, inner_vals, 2);
    return bpl_dict(outer_keys, outer_vals, 2);
}

static size_t archive_encode(bpl_obj *plain, uint8_t *buf, size_t cap) {
    bpl_arch *arch = bpl_arch_new();
    size_t n = arch ? bpl_arch_encode(arch, plain, buf, cap) : 0;
    bpl_arch_free(arch);
    return n;
}

static char *read_attribute(dtx_conn *dtx, const uint8_t *element, size_t element_len,
                            const char *name) {
    uint8_t buf_a[8192], buf_b[8192];
    bpl_obj *element_obj = wrapped_object("AXAuditElement_v1", "PlatformElementValue_v1",
                                          bpl_data(element, element_len));
    bpl_obj *attribute_obj = wrapped_object("AXAuditElementAttribute_v1", "AttributeNameValue_v1",
                                            bpl_string(name));
    if (element_obj == NULL || attribute_obj == NULL) {
        bpl_free(element_obj);
        bpl_free(attribute_obj);
        return NULL;
    }
    dtx_arg args[2];
    args[0].kind = DTX_ARG_BYTES;
    args[0].bytes = buf_a;
    args[0].bytes_len = archive_encode(element_obj, buf_a, sizeof(buf_a));
    args[1].kind = DTX_ARG_BYTES;
    args[1].bytes = buf_b;
    args[1].bytes_len = archive_encode(attribute_obj, buf_b, sizeof(buf_b));
    bpl_free(element_obj);
    bpl_free(attribute_obj);
    if (args[0].bytes_len == 0 || args[1].bytes_len == 0) {
        return NULL;
    }
    char err[256] = {0};
    bpl_value *reply = dtx_invoke(dtx, 0, "deviceElement:valueForAttribute:", args, 2, err,
                                  sizeof(err));
    if (reply == NULL) {
        return NULL;
    }
    const char *text = extract_string(reply, 0);
    char *copy = text != NULL ? strdup(text) : NULL;
    bpl_value_free(reply);
    return copy;
}

static bpl_obj *move_options(void) {
    char **opt_keys = calloc(3, sizeof(char *));
    bpl_obj **opt_vals = calloc(3, sizeof(bpl_obj *));
    if (opt_keys == NULL || opt_vals == NULL) {
        free(opt_keys);
        free(opt_vals);
        return NULL;
    }
    opt_keys[0] = strdup("direction");
    opt_vals[0] = passthrough(bpl_int(4)); /* next */
    opt_keys[1] = strdup("includeContainers");
    opt_vals[1] = passthrough(bpl_int(1));
    opt_keys[2] = strdup("allowNonAX");
    opt_vals[2] = passthrough(bpl_int(0));

    char **keys = calloc(2, sizeof(char *));
    bpl_obj **vals = calloc(2, sizeof(bpl_obj *));
    if (keys == NULL || vals == NULL) {
        free(keys);
        free(vals);
        return NULL;
    }
    keys[0] = strdup("ObjectType");
    vals[0] = bpl_string("passthrough");
    keys[1] = strdup("Value");
    vals[1] = bpl_dict(opt_keys, opt_vals, 3);
    return bpl_dict(keys, vals, 2);
}

static void free_element(ax_element *element) {
    free(element->caption);
    free(element->label);
    free(element->value);
    free(element->identifier);
    free(element->platform_id);
}

void ax_tree_free(ax_tree *tree) {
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

int ax_walk(const char *udid, size_t max_elements, ax_tree *out, char *err, size_t errlen) {
    memset(out, 0, sizeof(*out));
    tunnel_session session;
    if (tunnel_open(udid, &session, err, errlen) != 0) {
        return -1;
    }
    uint32_t port = rsd_service_port(&session.rsd, AX_SHIM);
    if (port == 0) {
        snprintf(err, errlen, "%s is not offered", AX_SHIM);
        tunnel_close(&session);
        return -1;
    }
    dtx_conn *dtx = dtx_connect(session.ip, (int)port, 1, err, errlen);
    if (dtx == NULL) {
        tunnel_close(&session);
        return -1;
    }

    int rc = -1;
    uint8_t buf[8192];
    dtx_arg arg;
    bpl_obj *monitor = bpl_int(1);
    arg.kind = DTX_ARG_BYTES;
    arg.bytes = buf;
    arg.bytes_len = archive_encode(monitor, buf, sizeof(buf));
    bpl_free(monitor);
    if (arg.bytes_len == 0 ||
        dtx_send(dtx, 0, "deviceSetAppMonitoringEnabled:", &arg, 1, err, errlen) != 0) {
        goto done;
    }
    bpl_obj *event_type = bpl_int(0);
    arg.bytes_len = archive_encode(event_type, buf, sizeof(buf));
    bpl_free(event_type);
    if (arg.bytes_len == 0 ||
        dtx_send(dtx, 0, "deviceInspectorSetMonitoredEventType:", &arg, 1, err, errlen) != 0) {
        goto done;
    }

    out->items = calloc(max_elements ? max_elements : 1, sizeof(*out->items));
    if (out->items == NULL) {
        snprintf(err, errlen, "out of memory");
        goto done;
    }

    for (size_t move = 0; move < max_elements; move++) {
        bpl_obj *options = move_options();
        if (options == NULL) {
            snprintf(err, errlen, "out of memory");
            break;
        }
        arg.bytes_len = archive_encode(options, buf, sizeof(buf));
        bpl_free(options);
        if (arg.bytes_len == 0 ||
            dtx_send(dtx, 0, "deviceInspectorMoveWithOptions:", &arg, 1, err, errlen) != 0) {
            break;
        }
        bpl_value *event = dtx_wait_event(dtx, FOCUS_EVENT, err, errlen);
        if (event == NULL) {
            break;
        }
        const bpl_value *platform = find_value(event, "PlatformElementValue_v1", 0);
        if (platform == NULL || platform->kind != BPL_DATA) {
            bpl_value_free(event);
            continue;
        }
        int seen = 0;
        for (size_t i = 0; i < out->count; i++) {
            if (out->items[i].platform_id_len == platform->data_len &&
                memcmp(out->items[i].platform_id, platform->data, platform->data_len) == 0) {
                seen = 1;
                break;
            }
        }
        if (seen) {
            bpl_value_free(event);
            rc = 0;
            break;
        }

        ax_element *item = &out->items[out->count];
        item->platform_id = malloc(platform->data_len ? platform->data_len : 1);
        if (item->platform_id == NULL) {
            bpl_value_free(event);
            break;
        }
        memcpy(item->platform_id, platform->data, platform->data_len);
        item->platform_id_len = platform->data_len;
        item->caption = find_string_copy(event, "CaptionTextValue_v1");
        if (item->caption == NULL || item->caption[0] == 0) {
            free(item->caption);
            item->caption = find_string_copy(event, "SpokenDescriptionValue_v1");
        }
        item->label = read_attribute(dtx, platform->data, platform->data_len, "Label");
        item->value = read_attribute(dtx, platform->data, platform->data_len, "Value");
        item->identifier = read_attribute(dtx, platform->data, platform->data_len, "Identifier");
        out->count++;
        bpl_value_free(event);
    }
    if (out->count > 0) {
        rc = 0;
    }

done:
    dtx_close(dtx);
    tunnel_close(&session);
    if (rc != 0) {
        ax_tree_free(out);
    }
    return rc;
}
