/*
 * c11-ios — tools/discover.c
 * Copyright (c) 2026 Aleksey Cherkasskiy
 * SPDX-License-Identifier: MIT
 *
 * Browse _remoted._tcp over Bonjour and print every candidate RSD endpoint
 * with its IPv6 addresses. This is step 1 of the QUIC tunnel spike.
 */

#include <arpa/inet.h>
#include <dns_sd.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>

typedef struct {
    char name[256];
    char regtype[128];
    char domain[128];
    char host[256];
    uint16_t port;
} candidate;

static candidate found[16];
static size_t found_count = 0;

static void resolve_cb(DNSServiceRef sdRef, DNSServiceFlags flags, uint32_t ifIndex,
                       DNSServiceErrorType err, const char *fullname, const char *hosttarget,
                       uint16_t port, uint16_t txtLen, const unsigned char *txtRecord, void *ctx);

static void browse_cb(DNSServiceRef sdRef, DNSServiceFlags flags, uint32_t ifIndex,
                      DNSServiceErrorType err, const char *serviceName, const char *regtype,
                      const char *replyDomain, void *ctx) {
    (void)sdRef;
    (void)flags;
    (void)ifIndex;
    (void)ctx;
    if (err != kDNSServiceErr_NoError) {
        return;
    }
    DNSServiceRef resolve = NULL;
    if (DNSServiceResolve(&resolve, 0, 0, serviceName, regtype, replyDomain, resolve_cb, NULL) !=
        kDNSServiceErr_NoError) {
        return;
    }
    /* The spike resolves synchronously; each resolve gets its own socket. */
    int fd = DNSServiceRefSockFD(resolve);
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    struct timeval tv = {.tv_sec = 2, .tv_usec = 0};
    if (select(fd + 1, &rfds, NULL, NULL, &tv) > 0) {
        DNSServiceProcessResult(resolve);
    }
    DNSServiceRefDeallocate(resolve);
}

static void getaddr_cb(DNSServiceRef sdRef, DNSServiceFlags flags, uint32_t ifIndex,
                       DNSServiceErrorType err, const char *hostname, const struct sockaddr *address,
                       uint32_t ttl, void *ctx) {
    (void)sdRef;
    (void)flags;
    (void)ttl;
    (void)ctx;
    if (err != kDNSServiceErr_NoError || address == NULL) {
        return;
    }
    if (address->sa_family != AF_INET6) {
        return;
    }
    const struct sockaddr_in6 *a6 = (const struct sockaddr_in6 *)address;
    char ip[INET6_ADDRSTRLEN] = {0};
    inet_ntop(AF_INET6, &a6->sin6_addr, ip, sizeof(ip));
    printf("%s%%%u (%s) port=%u\n", ip, ifIndex, hostname, ntohs(a6->sin6_port));
}

static void resolve_cb(DNSServiceRef sdRef, DNSServiceFlags flags, uint32_t ifIndex,
                       DNSServiceErrorType err, const char *fullname, const char *hosttarget,
                       uint16_t port, uint16_t txtLen, const unsigned char *txtRecord, void *ctx) {
    (void)sdRef;
    (void)flags;
    (void)ifIndex;
    (void)txtLen;
    (void)txtRecord;
    (void)ctx;
    if (err != kDNSServiceErr_NoError) {
        return;
    }
    printf("%s -> %s port=%u\n", fullname, hosttarget, ntohs(port));

    DNSServiceRef addr = NULL;
    if (DNSServiceGetAddrInfo(&addr, 0, ifIndex, kDNSServiceProtocol_IPv6, hosttarget, getaddr_cb,
                              NULL) != kDNSServiceErr_NoError) {
        return;
    }
    int fd = DNSServiceRefSockFD(addr);
    for (int i = 0; i < 10; i++) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
        if (select(fd + 1, &rfds, NULL, NULL, &tv) <= 0) {
            break;
        }
        DNSServiceProcessResult(addr);
    }
    DNSServiceRefDeallocate(addr);
}

int main(void) {
    DNSServiceRef ref = NULL;
    DNSServiceErrorType err =
        DNSServiceBrowse(&ref, 0, 0, "_remoted._tcp", NULL, browse_cb, NULL);
    if (err != kDNSServiceErr_NoError) {
        fprintf(stderr, "browse: %d\n", err);
        return 1;
    }
    int fd = DNSServiceRefSockFD(ref);
    time_t deadline = time(NULL) + 5;
    while (time(NULL) < deadline) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
        if (select(fd + 1, &rfds, NULL, NULL, &tv) > 0) {
            if (DNSServiceProcessResult(ref) != kDNSServiceErr_NoError) {
                break;
            }
        }
    }
    DNSServiceRefDeallocate(ref);
    (void)found_count;
    return 0;
}
