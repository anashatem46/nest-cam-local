// One IPv4 HAP service. Encode records from the ADK's current TXT values.
#include "HAPPlatformServiceDiscovery+Init.h"
#include "native.h"
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

extern struct in_addr bind_ip;
static int fd = -1;
static struct sockaddr_in group;
static HAPPlatformFileHandleRef handle;
static HAPPlatformTimerRef timer;
static char instance[96], host[48];
static const char service[] = "_hap._tcp.local";
static uint16_t port;
static uint8_t packet[1200];
static size_t used, ttl_offsets[4];
static HAPTime last_reply;
static bool local;

static void check(bool ok) {
    if (!ok) {
        fputs("mDNS initialization or output failed\n", stderr);
        exit(1);
    }
}

static void append(const void *data, size_t n) {
    check(n <= sizeof packet - used);
    if (n)
        memcpy(packet + used, data, n);
    used += n;
}

static void word(uint16_t n) {
    n = htons(n);
    append(&n, 2);
}

static void name(const char *s) {
    while (*s) {
        size_t n = strcspn(s, ".");
        check(n && n <= 63);
        append(&(uint8_t){n}, 1);
        append(s, n);
        s += n;
        if (*s)
            ++s;
    }
    append("", 1);
}

static size_t record(int index, const char *owner, int type) {
    name(owner);
    word(type);
    word(type == 12 ? 1 : 0x8001);
    ttl_offsets[index] = used;
    word(0);
    word(120);
    word(0);
    return used;
}

static void finish(size_t pos) {
    uint16_t n = htons(used - pos);
    memcpy(packet + pos - 2, &n, 2);
}

static void announce(void) {
    if (!local)
        check(sendto(fd, packet, used, 0, (struct sockaddr *)&group, sizeof group) == (ssize_t)used);
}

static void repeat(HAPPlatformTimerRef t, void *context) {
    timer = 0;
    announce();
}

// Bound both label output and compression jumps. Never echo input bytes.
static bool interested(const uint8_t *p, size_t n) {
    if (n < 12 || (p[2] & 0xf8))
        return false;
    unsigned count = p[4] * 256u + p[5];
    size_t off = 12;
    for (unsigned i = 0; i < count; ++i) {
        char q[256];
        size_t len = 0, next = 0;
        unsigned jumps = 0;
        for (;;) {
            if (off >= n)
                return false;
            unsigned k = p[off++];
            if (!k)
                break;
            if ((k & 192) == 192) {
                if (++jumps > 8 || off >= n)
                    return false;
                if (!next)
                    next = off + 1;
                off = (k & 63) * 256 + p[off];
                continue;
            }
            if (k > 63 || off + k > n || len + k + 1 >= sizeof q)
                return false;
            if (len)
                q[len++] = '.';
            memcpy(q + len, p + off, k);
            len += k;
            off += k;
        }
        if (next)
            off = next;
        if (off + 4 > n)
            return false;
        off += 4;
        q[len] = 0;
        if (!strcasecmp(q, service) || !strcasecmp(q, instance) || !strcasecmp(q, host))
            return true;
    }
    return false;
}

static void receive_query(HAPPlatformFileHandleRef h, HAPPlatformFileHandleEvent event, void *ctx) {
    struct sockaddr_in peer;
    socklen_t len = sizeof peer;
    uint8_t buf[1500];
    ssize_t n = recvfrom(fd, buf, sizeof buf, MSG_DONTWAIT, (struct sockaddr *)&peer, &len);
    HAPTime now = HAPPlatformClockGetCurrent();
    if (n <= 0 || now - last_reply < 200 || !interested(buf, n))
        return;
    last_reply = now;
    if (local)
        sendto(fd, packet, used, 0, (struct sockaddr *)&peer, len);
    else
        announce();
}

void HAPPlatformServiceDiscoveryCreate(HAPPlatformServiceDiscoveryRef s,
                                       const HAPPlatformServiceDiscoveryOptions *opts) {}

void HAPPlatformServiceDiscoveryUpdateTXTRecords(HAPPlatformServiceDiscoveryRef s,
                                                 HAPPlatformServiceDiscoveryTXTRecord *txt,
                                                 size_t count) {
    used = 0;
    word(0);
    word(0x8400);
    word(0);
    word(4);
    word(0);
    word(0);
    size_t pos = record(0, service, 12);
    name(instance);
    finish(pos);
    pos = record(1, instance, 33);
    word(0);
    word(0);
    word(port);
    name(host);
    finish(pos);
    pos = record(2, instance, 16);
    for (size_t i = 0; i < count; ++i) {
        size_t key = strlen(txt[i].key), val = txt[i].value.numBytes;
        check(key + val < 255);
        append(&(uint8_t){key + val + 1}, 1);
        append(txt[i].key, key);
        append("=", 1);
        append(txt[i].value.bytes, val);
    }
    finish(pos);
    pos = record(3, host, 1);
    append(&bind_ip, 4);
    finish(pos);
    announce();
    if (timer)
        HAPPlatformTimerDeregister(timer);
    check(!HAPPlatformTimerRegister(&timer, HAPPlatformClockGetCurrent() + 1000, repeat, NULL));
}

void HAPPlatformServiceDiscoveryRegister(HAPPlatformServiceDiscoveryRef s, const char *label,
                                         const char *protocol, HAPNetworkPort tcp,
                                         HAPPlatformServiceDiscoveryTXTRecord *txt, size_t count) {
    check(!strcmp(protocol, "_hap._tcp") && fd == -1);
    snprintf(instance, sizeof instance, "%s %.6s.%s", label, native_serial, service);
    snprintf(host, sizeof host, "nest-%s.local", native_serial);
    port = tcp;
    local = bind_ip.s_addr == htonl(INADDR_LOOPBACK);
    group = (struct sockaddr_in){.sin_family = AF_INET,
                                 .sin_port = htons(local ? (uint16_t)(native_port + 1) : 5353),
                                 .sin_addr.s_addr = local ? bind_ip.s_addr : inet_addr("224.0.0.251")};
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    check(fd >= 0);
    struct sockaddr_in listen_addr = group;
    if (!local) {
        int one = 1;
        unsigned char ttl = 255;
        struct ip_mreq req = {.imr_multiaddr = group.sin_addr, .imr_interface = bind_ip};
        check(!setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one));
#ifdef __APPLE__
        check(!setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one));
#endif
        check(!setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &bind_ip, sizeof bind_ip));
        check(!setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl));
        check(!setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &req, sizeof req));
        listen_addr.sin_addr.s_addr = INADDR_ANY;
    }
    check(!bind(fd, (struct sockaddr *)&listen_addr, sizeof listen_addr));
    check(!HAPPlatformFileHandleRegister(
        &handle, fd, (HAPPlatformFileHandleEvent){.isReadyForReading = true}, receive_query, NULL));
    HAPPlatformServiceDiscoveryUpdateTXTRecords(s, txt, count);
}

void HAPPlatformServiceDiscoveryStop(HAPPlatformServiceDiscoveryRef s) {
    if (timer)
        HAPPlatformTimerDeregister(timer);
    timer = 0;
    for (int i = 0; i < 4; ++i)
        memset(packet + ttl_offsets[i], 0, 4);
    announce();
    HAPPlatformFileHandleDeregister(handle);
    close(fd);
    fd = -1;
}
