/*
 * c11-ios — src/afc.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "afc.h"
#include "internal.h"

#define AFC_SERVICE "com.apple.afc"
#define AFC_OP_STATUS 0x1
#define AFC_OP_DATA 0x2
#define AFC_OP_READ_DIR 0x3
#define AFC_OP_GET_FILE_INFO 0xa
#define AFC_OP_FILE_OPEN 0xd
#define AFC_OP_FILE_READ 0xf
#define AFC_OP_FILE_READ_OFFSET 0x27
#define AFC_OP_FILE_WRITE 0x10
#define AFC_OP_FILE_WRITE_OFFSET 0x28
#define AFC_OP_FILE_CLOSE 0x14
#define AFC_OP_FILE_OPEN_RESULT 0xe

#define AFC_MODE_RDONLY 1
#define AFC_MODE_RW 2
#define AFC_MODE_WRONLY 3

typedef struct {
    void *session;
    int fd;
    uint64_t pkt;
} afc_conn;

static void put_le64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

static uint64_t get_le64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) {
        v = (v << 8) | p[i];
    }
    return v;
}

static int conn_send(afc_conn *c, uint64_t op, const void *payload, uint64_t len, char *err,
                     size_t errlen) {
    uint8_t header[40];
    memcpy(header, "CFA6LPAA", 8);
    put_le64(header + 8, len + 40);
    put_le64(header + 16, len + 40);
    put_le64(header + 24, ++c->pkt);
    put_le64(header + 32, op);
    if (c->session != NULL) {
        if (tls_raw_write(c->session, header, sizeof(header), err, errlen) != 0 ||
            (len > 0 && tls_raw_write(c->session, payload, (size_t)len, err, errlen) != 0)) {
            return -1;
        }
        return 0;
    }
    if (write(c->fd, header, sizeof(header)) != (ssize_t)sizeof(header) ||
        (len > 0 && write(c->fd, payload, (size_t)len) != (ssize_t)len)) {
        snprintf(err, errlen, "afc: write packet");
        return -1;
    }
    return 0;
}

/* conn_send_write mirrors the device expectation for FileRefWrite: the counted
 * packet holds only the 8-byte handle, the data follows it in the stream. */
static int conn_send_write(afc_conn *c, uint64_t handle, uint64_t offset, const void *data,
                           size_t len, char *err, size_t errlen) {
    uint8_t header[40];
    memcpy(header, "CFA6LPAA", 8);
    put_le64(header + 8, len + 40 + 16);
    put_le64(header + 16, 40 + 16);
    put_le64(header + 24, ++c->pkt);
    put_le64(header + 32, AFC_OP_FILE_WRITE_OFFSET);
    uint8_t *packet = malloc(sizeof(header) + 16 + len);
    if (packet == NULL) {
        snprintf(err, errlen, "afc: out of memory");
        return -1;
    }
    memcpy(packet, header, sizeof(header));
    put_le64(packet + sizeof(header), handle);
    put_le64(packet + sizeof(header) + 8, offset);
    if (len > 0) {
        memcpy(packet + sizeof(header) + 16, data, len);
    }
    int rc;
    if (c->session != NULL) {
        rc = tls_raw_write(c->session, packet, sizeof(header) + 16 + len, err, errlen);
    } else {
        rc = write(c->fd, packet, sizeof(header) + 16 + len) == (ssize_t)(sizeof(header) + 16 + len)
                 ? 0
                 : -1;
        if (rc != 0) {
            snprintf(err, errlen, "afc: write packet");
        }
    }
    free(packet);
    return rc;
}

static int conn_recv(afc_conn *c, uint64_t *op, char **payload, uint64_t *len, char *err,
                     size_t errlen) {
    uint8_t header[40];
    if (c->session != NULL) {
        if (tls_raw_read_exact(c->session, header, sizeof(header), err, errlen) != 0) {
            return -1;
        }
    } else {
        size_t off = 0;
        while (off < sizeof(header)) {
            ssize_t n = read(c->fd, header + off, sizeof(header) - off);
            if (n <= 0) {
                snprintf(err, errlen, "afc: read header");
                return -1;
            }
            off += (size_t)n;
        }
    }
    if (memcmp(header, "CFA6LPAA", 8) != 0) {
        if (getenv("C11_AFC_DEBUG")) {
            fprintf(stderr, "afc: header bytes: ");
            for (int i = 0; i < 24; i++) fprintf(stderr, "%02x", header[i]);
            fprintf(stderr, "\n");
        }
        snprintf(err, errlen, "afc: bad magic");
        return -1;
    }
    uint64_t total = get_le64(header + 8);
    uint64_t this_len = get_le64(header + 16);
    *op = get_le64(header + 32);
    if (total < 40 || this_len < 40 || this_len > total) {
        snprintf(err, errlen, "afc: bad packet length");
        return -1;
    }
    /* Response packets carry their body across entire_length; this_length only
     * covers the leading fragment (often just the 40-byte header). */
    uint64_t body = total - 40;
    char *buf = malloc((size_t)body + 1);
    if (buf == NULL) {
        return -1;
    }
    size_t off = 0;
    if (c->session != NULL) {
        if (tls_raw_read_exact(c->session, buf, (size_t)body, err, errlen) != 0) {
            free(buf);
            return -1;
        }
        off = (size_t)body;
    } else {
        while (off < body) {
            ssize_t n = read(c->fd, buf + off, (size_t)(body - off));
            if (n <= 0) {
                free(buf);
                snprintf(err, errlen, "afc: read payload");
                return -1;
            }
            off += (size_t)n;
        }
    }
    buf[body] = 0;
    *payload = buf;
    *len = body;
    return 0;
}

/* recv_data skips empty acknowledgements until a DATA packet with a body, or
 * reports a status error. Some services send an empty packet first. */
static int recv_data(afc_conn *c, char **payload, uint64_t *len, char *err, size_t errlen) {
    for (int attempt = 0; attempt < 3; attempt++) {
        uint64_t op = 0;
        char *buf = NULL;
        uint64_t n = 0;
        if (conn_recv(c, &op, &buf, &n, err, errlen) != 0) {
            return -1;
        }
        if (op == AFC_OP_DATA && n > 0) {
            *payload = buf;
            *len = n;
            return 0;
        }
        if (op == AFC_OP_STATUS) {
            uint64_t status = n >= 8 ? get_le64((const uint8_t *)buf) : 1;
            if (status != 0) {
                snprintf(err, errlen, "afc: status %llu", (unsigned long long)status);
                free(buf);
                return -1;
            }
        }
        free(buf);
    }
    snprintf(err, errlen, "afc: no data packet");
    return -1;
}

static int expect_status(afc_conn *c, char *err, size_t errlen) {
    uint64_t op = 0, len = 0;
    char *payload = NULL;
    if (conn_recv(c, &op, &payload, &len, err, errlen) != 0) {
        return -1;
    }
    int rc = -1;
    if (getenv("C11_AFC_DEBUG")) {
        fprintf(stderr, "afc: status reply op=0x%llx len=%llu\n", (unsigned long long)op,
                (unsigned long long)len);
    }
    if (op == AFC_OP_STATUS && len >= 8) {
        uint64_t status = get_le64((const uint8_t *)payload);
        if (status == 0) {
            rc = 0;
        } else {
            snprintf(err, errlen, "afc: status %llu", (unsigned long long)status);
        }
    } else {
        snprintf(err, errlen, "afc: unexpected reply op 0x%llx", (unsigned long long)op);
    }
    free(payload);
    return rc;
}

static int afc_open(afc_conn *c, const char *path, uint64_t mode, uint64_t *handle, char *err,
                    size_t errlen) {
    size_t path_len = strlen(path);
    size_t total = 8 + path_len + 1;
    char *payload = calloc(1, total);
    if (payload == NULL) {
        return -1;
    }
    put_le64((uint8_t *)payload, mode);
    memcpy(payload + 8, path, path_len);
    int rc = conn_send(c, AFC_OP_FILE_OPEN, payload, total, err, errlen);
    free(payload);
    if (rc != 0) {
        return -1;
    }
    uint64_t op = 0, len = 0;
    char *reply = NULL;
    if (conn_recv(c, &op, &reply, &len, err, errlen) != 0) {
        return -1;
    }
    if (getenv("C11_AFC_DEBUG")) {
        fprintf(stderr, "afc: open reply op=0x%llx len=%llu\n", (unsigned long long)op,
                (unsigned long long)len);
    }
    if (op != AFC_OP_FILE_OPEN_RESULT || len < 8) {
        snprintf(err, errlen, "afc: open failed (op 0x%llx len %llu)", (unsigned long long)op,
                 (unsigned long long)len);
        free(reply);
        return -1;
    }
    *handle = get_le64((const uint8_t *)reply);
    free(reply);
    return 0;
}

static void afc_close(afc_conn *c, uint64_t handle) {
    uint8_t payload[8];
    put_le64(payload, handle);
    char err[64];
    (void)conn_send(c, AFC_OP_FILE_CLOSE, payload, sizeof(payload), err, sizeof(err));
    (void)expect_status(c, err, sizeof(err));
}

int afc_size(const char *udid, const char *remote_path, uint64_t *size, char *err, size_t errlen) {
    *size = 0;
    afc_conn c = {0};
    if (service_open(udid, AFC_SERVICE, &c.session, &c.fd, err, errlen) != 0) {
        return -1;
    }
    int rc = -1;
    size_t path_len = strlen(remote_path) + 1;
    char *pathz = calloc(1, path_len);
    if (pathz == NULL) {
        goto done;
    }
    memcpy(pathz, remote_path, path_len - 1);
    int sent = conn_send(&c, AFC_OP_GET_FILE_INFO, pathz, path_len, err, errlen);
    free(pathz);
    if (sent != 0) {
        goto done;
    }
    uint64_t len = 0;
    char *payload = NULL;
    if (recv_data(&c, &payload, &len, err, errlen) != 0) {
        goto done;
    }
    if (getenv("C11_AFC_DEBUG")) {
        fprintf(stderr, "afc: info reply len=%llu: ", (unsigned long long)len);
        for (size_t i = 0; i < len && i < 64; i++) {
            unsigned char ch = (unsigned char)payload[i];
            fprintf(stderr, ch >= 32 && ch < 127 ? "%c." : "%02x.", ch);
        }
        fprintf(stderr, "\n");
    }
    /* Key/value stream of C strings: "st_size\0" then the decimal value. */
    for (size_t i = 0; i + 8 <= len; i++) {
        if (memcmp(payload + i, "st_size", 7) == 0 && payload[i + 7] == 0) {
            const char *val = payload + i + 8;
            if (val < payload + len) {
                *size = strtoull(val, NULL, 10);
                rc = 0;
            }
            break;
        }
    }
    if (rc != 0) {
        snprintf(err, errlen, "afc: st_size not found");
    }
    free(payload);
done:
    if (c.session != NULL) {
        lockdown_tls_end(c.session);
    }
    close(c.fd);
    return rc;
}

int afc_put(const char *udid, const char *remote_path, const void *data, size_t len, char *err,
            size_t errlen) {
    afc_conn c = {0};
    if (service_open(udid, AFC_SERVICE, &c.session, &c.fd, err, errlen) != 0) {
        return -1;
    }
    int rc = -1;
    uint64_t handle = 0;
    if (afc_open(&c, remote_path, AFC_MODE_WRONLY, &handle, err, errlen) != 0) {
        goto done;
    }
    for (size_t off = 0; off < len;) {
        size_t chunk = len - off;
        if (chunk > 1 << 20) {
            chunk = 1 << 20;
        }
        int wrc = conn_send_write(&c, handle, off, (const char *)data + off, chunk, err, errlen);
        if (wrc != 0) {
            afc_close(&c, handle);
            goto done;
        }
        if (expect_status(&c, err, errlen) != 0) {
            afc_close(&c, handle);
            goto done;
        }
        off += chunk;
    }
    afc_close(&c, handle);
    rc = 0;
done:
    if (c.session != NULL) {
        lockdown_tls_end(c.session);
    }
    close(c.fd);
    return rc;
}

struct afc_session {
    afc_conn conn;
};

afc_session *afc_session_open(const char *udid, const char *service, char *err, size_t errlen) {
    afc_session *session = calloc(1, sizeof(*session));
    if (session == NULL) {
        snprintf(err, errlen, "out of memory");
        return NULL;
    }
    if (service_open(udid, service, &session->conn.session, &session->conn.fd, err, errlen) != 0) {
        free(session);
        return NULL;
    }
    return session;
}

void afc_session_close(afc_session *session) {
    if (session == NULL) {
        return;
    }
    if (session->conn.session != NULL) {
        lockdown_tls_end(session->conn.session);
    }
    close(session->conn.fd);
    free(session);
}

int afc_session_read(afc_session *session, const char *remote_path, char **out, size_t *out_len,
                     char *err, size_t errlen) {
    *out = NULL;
    *out_len = 0;
    if (session == NULL) {
        snprintf(err, errlen, "afc: no session");
        return -1;
    }
    afc_conn *c = &session->conn;
    uint64_t handle = 0;
    if (afc_open(c, remote_path, AFC_MODE_RDONLY, &handle, err, errlen) != 0) {
        return -1;
    }
    size_t total = 0;
    char *acc = NULL;
    for (;;) {
        uint8_t payload[16];
        put_le64(payload, handle);
        put_le64(payload + 8, 1 << 20);
        if (conn_send(c, AFC_OP_FILE_READ, payload, sizeof(payload), err, errlen) != 0) {
            free(acc);
            afc_close(c, handle);
            return -1;
        }
        uint64_t len = 0;
        char *reply = NULL;
        if (recv_data(c, &reply, &len, err, errlen) != 0) {
            free(acc);
            afc_close(c, handle);
            return -1;
        }
        char *grown = realloc(acc, total + (size_t)len);
        if (grown == NULL) {
            free(reply);
            free(acc);
            afc_close(c, handle);
            snprintf(err, errlen, "afc: out of memory");
            return -1;
        }
        acc = grown;
        if (len > 0) {
            memcpy(acc + total, reply, (size_t)len);
        }
        total += (size_t)len;
        int eof = len < (1u << 20);
        free(reply);
        if (eof) {
            break;
        }
    }
    afc_close(c, handle);
    *out = acc;
    *out_len = total;
    return 0;
}

int afc_session_is_dir(afc_session *session, const char *remote_path, int *is_dir, char *err,
                       size_t errlen) {
    *is_dir = 0;
    if (session == NULL) {
        snprintf(err, errlen, "afc: no session");
        return -1;
    }
    size_t path_len = strlen(remote_path) + 1;
    char *pathz = calloc(1, path_len);
    if (pathz == NULL) {
        snprintf(err, errlen, "out of memory");
        return -1;
    }
    memcpy(pathz, remote_path, path_len - 1);
    int rc = conn_send(&session->conn, AFC_OP_GET_FILE_INFO, pathz, path_len, err, errlen);
    free(pathz);
    if (rc != 0) {
        return -1;
    }
    uint64_t len = 0;
    char *payload = NULL;
    if (recv_data(&session->conn, &payload, &len, err, errlen) != 0) {
        return -1;
    }
    if (getenv("C11_AFC_DEBUG")) {
        fprintf(stderr, "afc: info %s len=%llu: ", remote_path, (unsigned long long)len);
        for (size_t i = 0; i < len && i < 200; i++) {
            unsigned char ch = (unsigned char)payload[i];
            fprintf(stderr, ch >= 32 && ch < 127 ? "%c" : ".", ch);
        }
        fprintf(stderr, "\n");
    }
    /* Key/value stream of C strings. Current iOS reports st_ifmt
     * (S_IFREG/S_IFDIR); older builds may carry an octal st_mode. */
    int found = 0;
    for (size_t i = 0; i + 9 <= len; i++) {
        if (memcmp(payload + i, "st_ifmt", 7) == 0 && payload[i + 7] == 0) {
            const char *value = payload + i + 8;
            if (value < payload + len) {
                *is_dir = strcmp(value, "S_IFDIR") == 0;
                found = 1;
            }
            break;
        }
        if (memcmp(payload + i, "st_mode", 7) == 0 && payload[i + 7] == 0) {
            const char *value = payload + i + 8;
            if (value < payload + len) {
                unsigned long mode = strtoul(value, NULL, 8);
                *is_dir = (mode & 0170000) == 0040000;
                found = 1;
            }
            break;
        }
    }
    free(payload);
    if (!found) {
        snprintf(err, errlen, "afc: st_mode not found");
        return -1;
    }
    return 0;
}

int afc_session_list(afc_session *session, const char *remote_path, char ***names, size_t *count,
                     char *err, size_t errlen) {
    *names = NULL;
    *count = 0;
    if (session == NULL) {
        snprintf(err, errlen, "afc: no session");
        return -1;
    }
    size_t path_len = strlen(remote_path) + 1;
    char *pathz = calloc(1, path_len);
    if (pathz == NULL) {
        snprintf(err, errlen, "out of memory");
        return -1;
    }
    memcpy(pathz, remote_path, path_len - 1);
    int rc = conn_send(&session->conn, AFC_OP_READ_DIR, pathz, path_len, err, errlen);
    free(pathz);
    if (rc != 0) {
        return -1;
    }
    uint64_t len = 0;
    char *payload = NULL;
    if (recv_data(&session->conn, &payload, &len, err, errlen) != 0) {
        return -1;
    }
    char **list = calloc(len / 2 + 1, sizeof(*list));
    if (list == NULL) {
        free(payload);
        snprintf(err, errlen, "out of memory");
        return -1;
    }
    size_t used = 0;
    for (size_t off = 0; off < len;) {
        const char *name = payload + off;
        size_t n = strnlen(name, len - off);
        if (n == 0) {
            off++;
            continue;
        }
        if (strcmp(name, ".") != 0 && strcmp(name, "..") != 0 && strchr(name, '/') == NULL &&
            strstr(name, "..") == NULL) {
            char *copy = strdup(name);
            if (copy == NULL) {
                break;
            }
            list[used++] = copy;
        }
        off += n + 1;
    }
    free(payload);
    *names = list;
    *count = used;
    return 0;
}

void afc_session_free_names(char **names, size_t count) {
    if (names == NULL) {
        return;
    }
    for (size_t i = 0; i < count; i++) {
        free(names[i]);
    }
    free(names);
}

int afc_get(const char *udid, const char *remote_path, char **out, size_t *out_len, char *err,
            size_t errlen) {
    afc_session *session = afc_session_open(udid, AFC_SERVICE, err, errlen);
    if (session == NULL) {
        return -1;
    }
    int rc = afc_session_read(session, remote_path, out, out_len, err, errlen);
    afc_session_close(session);
    return rc;
}
