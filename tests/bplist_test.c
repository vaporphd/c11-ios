/*
 * c11-ios — tests/bplist_test.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * The reference blobs were produced by a working NSKeyedArchiver client, so
 * decoding them proves the reader handles real archives, not our own output.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bplist.h"

#define CHECK(x)                                                                     \
    do {                                                                             \
        if (!(x)) {                                                                  \
            fprintf(stderr, "fail line %d: %s\n", __LINE__, #x);                    \
            return 1;                                                                \
        }                                                                            \
    } while (0)

static size_t from_hex(const char *hex, uint8_t *out, size_t cap) {
    size_t n = strlen(hex) / 2;
    if (n > cap) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned value = 0;
        sscanf(hex + i * 2, "%2x", &value);
        out[i] = (uint8_t)value;
    }
    return n;
}

int main(void) {
    /* NSKeyedArchiver archive of the string "runningProcesses". */
    static const char *string_archive =
        "62706c6973743030d4010203040506090c5924617263686976657258246f626a65637473"
        "5424746f70582476657273696f6e5f100f4e534b657965644172636869766572a20708"
        "55246e756c6c5f101072756e6e696e6750726f636573736573d10a0b54726f6f748001"
        "12000186a008111b24293244474d6063686a0000000000000101000000000000000d00"
        "00000000000000000000000000006f";
    uint8_t buf[1024];
    size_t n = from_hex(string_archive, buf, sizeof(buf));
    bpl_value *archive = bpl_decode(buf, n);
    CHECK(archive != NULL);
    bpl_value *root = bpl_archive_root(archive);
    CHECK(root != NULL && root->kind == BPL_STRING);
    CHECK(strcmp(root->string, "runningProcesses") == 0);
    bpl_value_free(archive);

    /* Our encoder must round-trip through our decoder. */
    n = bpl_archive_string("deviceCapabilities", buf, sizeof(buf));
    CHECK(n > 0);
    archive = bpl_decode(buf, n);
    CHECK(archive != NULL);
    root = bpl_archive_root(archive);
    CHECK(root != NULL && root->kind == BPL_STRING);
    CHECK(strcmp(root->string, "deviceCapabilities") == 0);
    bpl_value_free(archive);

    /* An archived array of two strings (bpylist2 reference). */
    static const char *array_archive =
        "62706c6973743030d401020304050616195924617263686976657258246f626a65637473"
        "5424746f70582476657273696f6e5f100f4e534b657965644172636869766572a507080f"
        "141555246e756c6cd2090a0b0c5624636c6173735a4e532e6f626a656374738002a20d0e"
        "80038004d2101112135824636c61737365735a24636c6173736e616d65a113574e534172"
        "72617951615162d1171854726f6f74800112000186a008111b242932444a50555c67696c"
        "6e70757e898b9395979a9fa10000000000000101000000000000001a0000000000000000"
        "00000000000000a6";
    n = from_hex(array_archive, buf, sizeof(buf));
    archive = bpl_decode(buf, n);
    CHECK(archive != NULL);
    bpl_value *plain = bpl_unarchive(archive);
    CHECK(plain != NULL && plain->kind == BPL_ARRAY);
    CHECK(plain->item_count == 2);
    CHECK(plain->items[0]->kind == BPL_STRING && strcmp(plain->items[0]->string, "a") == 0);
    CHECK(plain->items[1]->kind == BPL_STRING && strcmp(plain->items[1]->string, "b") == 0);
    bpl_value_free(plain);
    bpl_value_free(archive);

    /* The archive builder round-trips a nested plain tree. */
    bpl_obj **items = calloc(2, sizeof(bpl_obj *));
    items[0] = bpl_string("x");
    items[1] = bpl_string("y");
    char **keys = calloc(2, sizeof(char *));
    bpl_obj **vals = calloc(2, sizeof(bpl_obj *));
    keys[0] = strdup("a");
    vals[0] = bpl_int(1);
    keys[1] = strdup("b");
    vals[1] = bpl_array(items, 2);
    bpl_obj *plain_tree = bpl_dict(keys, vals, 2);
    bpl_arch *builder = bpl_arch_new();
    CHECK(builder != NULL);
    n = bpl_arch_encode(builder, plain_tree, buf, sizeof(buf));
    CHECK(n > 0);
    bpl_arch_free(builder);
    bpl_free(plain_tree);
    archive = bpl_decode(buf, n);
    CHECK(archive != NULL);
    bpl_value *roundtrip = bpl_unarchive(archive);
    CHECK(roundtrip != NULL && roundtrip->kind == BPL_DICT);
    CHECK(roundtrip->pair_count == 2);
    const bpl_value *a = bpl_dict_get(roundtrip, "a");
    const bpl_value *b = bpl_dict_get(roundtrip, "b");
    CHECK(a != NULL && a->kind == BPL_INT && a->integer == 1);
    CHECK(b != NULL && b->kind == BPL_ARRAY && b->item_count == 2);
    CHECK(strcmp(b->items[1]->string, "y") == 0);
    bpl_value_free(roundtrip);
    bpl_value_free(archive);

    /* Custom classes with explicit UIDs, as AXP requests need. */
    {
        bpl_arch *custom = bpl_arch_new();
        CHECK(custom != NULL);
        size_t cls = bpl_arch_class(custom, "AXPTranslatorRequest");
        CHECK(cls != (size_t)-1);
        char **ck = calloc(2, sizeof(char *));
        bpl_obj **cv = calloc(2, sizeof(bpl_obj *));
        ck[0] = strdup("$class");
        cv[0] = bpl_uid(cls);
        ck[1] = strdup("requestType");
        cv[1] = bpl_int(4);
        size_t root = bpl_arch_put(custom, bpl_dict(ck, cv, 2));
        CHECK(root != (size_t)-1);
        n = bpl_arch_encode_root(custom, root, buf, sizeof(buf));
        CHECK(n > 0);
        bpl_arch_free(custom);
        bpl_value *arc = bpl_decode(buf, n);
        CHECK(arc != NULL);
        const bpl_value *objects = bpl_dict_get(arc, "$objects");
        CHECK(objects != NULL && objects->kind == BPL_ARRAY);
        CHECK(cls < objects->item_count && root < objects->item_count);
        const bpl_value *meta = objects->items[cls];
        CHECK(meta != NULL && meta->kind == BPL_DICT);
        CHECK(strcmp(bpl_dict_get(meta, "$classname")->string, "AXPTranslatorRequest") == 0);
        bpl_value_free(arc);
    }

    /* Apple encodes some IDs as 128-bit integers; the low word must decode. */
    {
        uint8_t wide[58];
        memset(wide, 0, sizeof(wide));
        memcpy(wide, "bplist00", 8);
        wide[8] = 0x14; /* integer, 16 bytes */
        static const uint8_t low[] = {0xf1, 0xa3, 0x5c, 0xdc, 0xbd, 0x70, 0x23, 0x27};
        memcpy(wide + 9 + 8, low, sizeof(low));
        wide[25] = 8;                     /* offset table entry */
        wide[32] = 1;                     /* offset size */
        wide[33] = 1;                     /* ref size */
        wide[41] = 1;                     /* object count */
        wide[57] = 25;                    /* offset table position */
        bpl_value *v = bpl_decode(wide, sizeof(wide));
        CHECK(v != NULL);
        CHECK(v->kind == BPL_INT);
        CHECK((uint64_t)v->integer == 0xf1a35cdcbd702327ULL);
        bpl_value_free(v);
    }

    /* UTF-16BE strings (Apple uses them for non-ASCII labels) decode to UTF-8. */
    {
        uint8_t wide[44];
        memset(wide, 0, sizeof(wide));
        memcpy(wide, "bplist00", 8);
        wide[8] = 0x61; /* UTF-16BE string, one code unit */
        wide[9] = 0x00;
        wide[10] = 0xb0; /* U+00B0 DEGREE SIGN */
        wide[11] = 8;    /* offset table entry */
        wide[18] = 1;    /* offset size */
        wide[19] = 1;    /* ref size */
        wide[27] = 1;    /* object count */
        wide[43] = 11;   /* offset table position */
        bpl_value *v = bpl_decode(wide, sizeof(wide));
        CHECK(v != NULL);
        CHECK(v->kind == BPL_STRING);
        CHECK(strcmp(v->string, "\xc2\xb0") == 0);
        bpl_value_free(v);
    }

    /* Large data bodies must not hit the small-body fast path. */
    {
        uint8_t *blob = malloc(4096);
        CHECK(blob != NULL);
        for (size_t i = 0; i < 4096; i++) {
            blob[i] = (uint8_t)(i * 7);
        }
        bpl_arch *large = bpl_arch_new();
        CHECK(large != NULL);
        bpl_obj *data = bpl_data(blob, 4096);
        CHECK(data != NULL);
        uint8_t large_buf[8192];
        size_t large_len = bpl_arch_encode(large, data, large_buf, sizeof(large_buf));
        bpl_arch_free(large);
        bpl_free(data);
        free(blob);
        CHECK(large_len > 0);
        bpl_value *arc = bpl_decode(large_buf, large_len);
        CHECK(arc != NULL);
        bpl_value *root = bpl_archive_root(arc);
        CHECK(root != NULL && root->kind == BPL_DATA && root->data_len == 4096);
        bpl_value_free(arc);
    }

    /* Truncated input must fail, not read past the buffer. */
    CHECK(bpl_decode(buf, 10) == NULL);

    puts("bplist ok");
    return 0;
}
