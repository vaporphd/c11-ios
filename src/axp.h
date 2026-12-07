/*
 * c11-ios — src/axp.h
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * AXP: AccessibilityPlatformTranslation over DTX. remoteAXService answers
 * archived AXPTranslatorRequests with AXPTranslatorResponses; unlike the
 * audit inspector, the responses carry element frames.
 */

#ifndef C11_IOS_AXP_H
#define C11_IOS_AXP_H

#include <stddef.h>
#include <stdint.h>

/* AXP request types, as iOS 27 answers them. */
enum {
    AXP_REQUEST_APP_OBJECT = 1,
    AXP_REQUEST_ATTRIBUTE = 2,
    AXP_REQUEST_FRONTMOST_APP = 4,
    AXP_REQUEST_ATTRIBUTES = 5,
    AXP_REQUEST_TREE_DUMP = 11,
};

/* AXP attribute numbers used by a walk. */
enum {
    AXP_ATTR_ATTRIBUTED_LABEL = 3,
    AXP_ATTR_CHILDREN = 8,
    AXP_ATTR_NAVIGATION_ORDER = 9,
    AXP_ATTR_FRAME = 21,
    AXP_ATTR_IDENTIFIER = 25,
    AXP_ATTR_IS_ELEMENT = 26,
    AXP_ATTR_IS_ENABLED = 27,
    AXP_ATTR_LABEL = 33,
    AXP_ATTR_ROLE = 45,
    AXP_ATTR_VALUE = 53,
    AXP_ATTR_AUTOMATION_TYPE = 61,
    AXP_ATTR_VALUE_DESC = 64,
};

/* One element identity: a process and an ID unique within it. */
typedef struct {
    int pid;
    uint64_t id;
    int is_app;
} axp_object;

typedef struct axp_value axp_value;

/* One decoded AXPTranslatorResponse. result is owned by root. */
typedef struct {
    int request_type;
    int attribute;
    int notification;
    int error;
    axp_object object;
    axp_value *result;
    axp_value *root;
} axp_response;

/* Decodes the archives inside one processDataFromRemoteDevice value until an
 * AXPTranslatorResponse appears. */
int axp_decode_response(const uint8_t *data, size_t len, axp_response *out, char *err,
                        size_t errlen);
void axp_response_free(axp_response *response);

/* Encodes an AXPTranslatorRequest the way NSKeyedArchiver does. */
typedef struct {
    int type;
    int attribute;
    int client_type;
    const axp_object *object; /* optional */
    const int *attributes;    /* optional */
    size_t attribute_count;
} axp_request;

size_t axp_build_request(const axp_request *request, uint8_t *out, size_t cap);

/* One walked element, flattened in walk order. */
typedef struct {
    int parent;
    int depth;
    char *label;
    char *value;
    char *value_desc;
    char *identifier;
    char *role;
    double x;
    double y;
    double w;
    double h;
    int has_frame;
    int enabled;
    int is_app;
    int children;
    int pid;
    uint64_t object_id;
} axp_element;

typedef struct {
    axp_element *items;
    size_t count;
} axp_tree;

/* A persistent AXP connection: tunnel, DTX and the accessibility
 * subscription. Walks reuse it. Not thread-safe; callers serialize. */
typedef struct axp_session axp_session;

axp_session *axp_session_open(const char *udid, char *err, size_t errlen);
int axp_session_walk(axp_session *session, size_t max_elements, axp_tree *out, char *err,
                     size_t errlen);
void axp_session_close(axp_session *session);

/* Connects to remoteAXService, subscribes, and walks the frontmost app. */
int axp_walk(const char *udid, size_t max_elements, axp_tree *out, char *err, size_t errlen);

void axp_tree_free(axp_tree *tree);

/* Inspection helpers used by tests and tools. */
const axp_value *axp_dict_int(const axp_value *dict, int64_t key);
int axp_value_rect(const axp_value *value, double *x, double *y, double *w, double *h);

#endif /* C11_IOS_AXP_H */
