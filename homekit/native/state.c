#include "HAP+KeyValueStoreDomains.h"
#include "HAPAccessorySetup.h"
#include "HAPCrypto.h"
#include "HAPPlatformKeyValueStore+Init.h"
#include "HAPPlatformKeyValueStore+SDKDomains.h"
#include "mbedtls/ctr_drbg.h"
#include "native.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef NATIVE_HAP_PORT
#define NATIVE_HAP_PORT 51928
#endif
struct in_addr bind_ip;
uint16_t native_port = NATIVE_HAP_PORT;
char native_serial[13];
const char *native_rtsp_conf;
const char *native_motion_file;
static int dir;
static bool initialize, enroll;
static volatile sig_atomic_t stopping;

// One private local store. The checksum covers version, serial and all ADK domains.
typedef struct {
    uint8_t used, domain, key, reserved;
    uint32_t length;
    uint8_t value[400];
} Entry;

static struct {
    uint8_t digest[32];
    uint32_t version;
    uint8_t serial[6], reserved[2];
    Entry entries[48];
} state;

static void require(bool ok, const char *reason) {
    if (!ok) {
        fprintf(stderr, "Native HAP stopped: %s\n", reason);
        exit(1);
    }
}

static void read_all(int fd, void *p, size_t n) {
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r < 0 && errno == EINTR)
            continue;
        require(r > 0, "short read");
        n -= r;
        p = (char *)p + r;
    }
    require(!close(fd), "close");
}

#ifndef __APPLE__
int native_read_entropy_fd(int fd, unsigned char *bytes, size_t n, int timeout_ms) {
    struct timespec start, now;
    if (fd < 0 || clock_gettime(CLOCK_MONOTONIC, &start) != 0)
        return -1;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, bytes + got, n - got);
        if (r > 0) {
            got += (size_t)r;
            continue;
        }
        if (r < 0 && errno == EINTR)
            continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
                return -1;
            int64_t elapsed_ms = (int64_t)(now.tv_sec - start.tv_sec) * 1000 +
                                 (int64_t)(now.tv_nsec - start.tv_nsec) / 1000000;
            int64_t rem = (int64_t)timeout_ms - elapsed_ms;
            if (rem <= 0)
                return -1;
            struct pollfd pfd = {.fd = fd, .events = POLLIN};
            int pr = poll(&pfd, 1, (int)rem);
            if (pr < 0 && errno == EINTR)
                continue;
            if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)))
                return -1;
            continue;
        }
        return -1;
    }
    return 0;
}

static int entropy(void *ctx, unsigned char *bytes, size_t n) {
    (void)ctx;
    int fd = open("/dev/random", O_RDONLY | O_NONBLOCK);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode)) {
        if (fd >= 0)
            close(fd);
        return -1;
    }
    int rc = native_read_entropy_fd(fd, bytes, n, 10000);
    if (close(fd) != 0)
        return -1;
    return rc;
}
#endif

void HAPPlatformRandomNumberFill(void *bytes, size_t n) {
#ifdef __APPLE__
    arc4random_buf(bytes, n);
#else
    static mbedtls_ctr_drbg_context rng;
    static bool ready;
    if (!ready) {
        mbedtls_ctr_drbg_init(&rng);
        require(!mbedtls_ctr_drbg_seed(&rng, entropy, NULL, NULL, 0), "random seed");
        ready = true;
    }
    require(!mbedtls_ctr_drbg_random(&rng, bytes, n), "random generation");
#endif
}

static void checksum(uint8_t digest[32]) {
    HAP_sha256(digest, (const uint8_t *)&state + 32, sizeof state - 32);
}

static void commit(void) {
    if (initialize)
        return;
    checksum(state.digest);
    int fd = open("state.new", O_CREAT | O_TRUNC | O_NOFOLLOW | O_WRONLY, 0600);
    require(fd >= 0 && write(fd, &state, sizeof state) == sizeof state && !fsync(fd) && !close(fd) &&
                !rename("state.new", "state") && !fsync(dir),
            "cannot commit pairing store");
}

void HAPPlatformKeyValueStoreCreate(HAPPlatformKeyValueStoreRef s,
                                    const HAPPlatformKeyValueStoreOptions *opts) {
    (void)s;
    (void)opts;
}

static Entry *find(uint8_t domain, uint8_t key) {
    for (Entry *e = state.entries; e < state.entries + 48; ++e)
        if (e->used && e->domain == domain && e->key == key)
            return e;
    return NULL;
}

HAPError HAPPlatformKeyValueStoreGet(HAPPlatformKeyValueStoreRef s, uint8_t domain, uint8_t key, void *p,
                                     size_t cap, size_t *n, bool *found) {
    Entry *e = find(domain, key);
    *found = e != NULL;
    if (e && p) {
        *n = cap < e->length ? cap : e->length;
        memcpy(p, e->value, *n);
    }
    return kHAPError_None;
}

HAPError HAPPlatformKeyValueStoreSet(HAPPlatformKeyValueStoreRef s, uint8_t domain, uint8_t key,
                                     const void *p, size_t n) {
    if (domain == kHAPKeyValueStoreDomain_Pairings)
        enroll = false;
    Entry *e = find(domain, key);
    if (!e) {
        for (size_t i = 0; i < 48; ++i)
            if (!state.entries[i].used) {
                e = state.entries + i;
                break;
            }
    }
    require(e && n <= sizeof e->value, "store capacity");
    *e = (Entry){.used = 1, .domain = domain, .key = key, .length = (uint32_t)n};
    if (n)
        memcpy(e->value, p, n);
    commit();
    return kHAPError_None;
}

HAPError HAPPlatformKeyValueStoreRemove(HAPPlatformKeyValueStoreRef s, uint8_t domain, uint8_t key) {
    Entry *e = find(domain, key);
    if (e) {
        memset(e, 0, sizeof *e);
        commit();
    }
    return kHAPError_None;
}

HAPError HAPPlatformKeyValueStoreEnumerate(HAPPlatformKeyValueStoreRef s, uint8_t domain,
                                           HAPPlatformKeyValueStoreEnumerateCallback cb, void *ctx) {
    bool more = true;
    for (unsigned k = 0; more && k < 256; ++k) {
        if (!find(domain, k))
            continue;
        HAPError err = cb(ctx, s, domain, k, &more);
        if (err)
            return err;
    }
    return kHAPError_None;
}

HAPError HAPPlatformKeyValueStorePurgeDomain(HAPPlatformKeyValueStoreRef s, uint8_t domain) {
    for (Entry *e = state.entries; e < state.entries + 48; ++e)
        if (e->domain == domain)
            memset(e, 0, sizeof *e);
    commit();
    return kHAPError_None;
}

static void stop(int sig) { stopping = 1; }

void native_open(int argc, char **argv) {
    require(argc >= 3,
            "usage: nest-hap NEW_DIRECTORY --init | DIRECTORY PRIVATE_IPV4 [--enroll] [--rtsp FILE] [--motion-file FILE]");
    umask(077);
    require(!setrlimit(RLIMIT_CORE, &(struct rlimit){0, 0}), "core limit");
    initialize = argc == 3 && !strcmp(argv[2], "--init");
    if (!initialize) {
        for (int i = 3; i < argc; ++i) {
            if (!strcmp(argv[i], "--enroll")) {
                enroll = true;
            } else if (!strcmp(argv[i], "--rtsp") && i + 1 < argc) {
                native_rtsp_conf = argv[++i];
            } else if (!strcmp(argv[i], "--motion-file") && i + 1 < argc) {
                native_motion_file = argv[++i];
            } else {
                require(false, "unknown or incomplete option");
            }
        }
    }
    if (initialize)
        require(!mkdir(argv[1], 0700), "need a new directory");
    dir = open(argv[1], O_DIRECTORY | O_NOFOLLOW | O_RDONLY);
    struct stat st;
    require(dir >= 0 && !fstat(dir, &st) && st.st_uid == geteuid() && (st.st_mode & 0777) == 0700 &&
                !flock(dir, LOCK_EX | LOCK_NB) && !fchdir(dir),
            "unsafe or busy private directory");
    if (initialize)
        return;
    require(inet_pton(AF_INET, argv[2], &bind_ip) == 1, "IPv4 required");
    uint32_t ip = ntohl(bind_ip.s_addr);
    require(ip == 0x7f000001 || ip >> 24 == 10 || ip >> 20 == 0xac1 || ip >> 16 == 0xc0a8,
            "private IPv4 required");
    int fd = open("state", O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    require(fd >= 0 && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
                st.st_uid == geteuid() && (st.st_mode & 0777) == 0600 && st.st_size == sizeof state,
            "missing or unsafe state");
    read_all(fd, &state, sizeof state);
    uint8_t digest[32];
    checksum(digest);
    require(!memcmp(digest, state.digest, 32) && state.version == 1, "damaged state");
    for (size_t i = 0; i < 48; ++i)
        require(state.entries[i].length <= 400, "invalid entry");
    for (size_t i = 0; i < 6; ++i)
        snprintf(native_serial + 2 * i, 3, "%02X", state.serial[i]);
    signal(SIGINT, stop);
    signal(SIGTERM, stop);
    signal(SIGPIPE, SIG_IGN);
}

void native_setup(HAPPlatformKeyValueStoreRef s) {
    if (!initialize) {
        for (size_t i = 0; i < 48; ++i)
            if (state.entries[i].used && state.entries[i].domain == kHAPKeyValueStoreDomain_Pairings) {
                enroll = false;
                return;
            }
        require(enroll, "unpaired, use --enroll to open setup");
        return;
    }
    state.version = 1;
    HAPPlatformRandomNumberFill(state.serial, sizeof state.serial);
    HAPSetupInfo info;
    HAPSetupCode code;
    HAPSetupID id;
    HAPAccessorySetupGenerateRandomSetupID(&id);
    HAPAccessorySetupGenerateRandomSetupCode(&code);
    HAPPlatformRandomNumberFill(info.salt, sizeof info.salt);
    HAP_srp_verifier(info.verifier, info.salt, (const uint8_t *)"Pair-Setup", 10,
                     (const uint8_t *)code.stringValue, 10);
    require(!HAPPlatformKeyValueStoreSet(s, kSDKKeyValueStoreDomain_Provisioning,
                                         kSDKKeyValueStoreKey_Provisioning_SetupInfo, &info,
                                         sizeof info) &&
                !HAPPlatformKeyValueStoreSet(s, kSDKKeyValueStoreDomain_Provisioning,
                                             kSDKKeyValueStoreKey_Provisioning_SetupID, &id, sizeof id),
            "provision");
    initialize = false;
    commit();
    puts(code.stringValue);
    exit(0);
}

static HAPTime deadline;
static bool paired;
bool native_enrolling(void) { return enroll && !stopping && HAPPlatformClockGetCurrent() < deadline; }
static void tick(HAPPlatformTimerRef ref, void *ctx) {
    HAPAccessoryServerRef *server = ctx;
    if (ref && getenv("NEST_MEASURE")) {
        struct rusage r;
        if (!getrusage(RUSAGE_SELF, &r))
#ifdef __APPLE__
            fprintf(stderr, "Peak RSS bytes %ld\n", r.ru_maxrss);
#else
            fprintf(stderr, "Peak RSS bytes %ld\n", r.ru_maxrss * 1024L);
#endif
    }
    bool current = HAPAccessoryServerIsPaired(server);
    if (stopping || (!current && (paired || !enroll || HAPPlatformClockGetCurrent() >= deadline))) {
        HAPAccessoryServerStop(server);
        HAPPlatformRunLoopStop();
        return;
    }
    if (current != paired || !ref)
        fprintf(stderr, "Native HAP TCP %u, %s\n", (unsigned)native_port,
                current ? "paired" : "enrollment open for 5 minutes");
    paired = current;
    HAPPlatformTimerRef next;
    require(!HAPPlatformTimerRegister(&next, HAPPlatformClockGetCurrent() + 250, tick, ctx), "timer");
}

void native_watch(HAPAccessoryServerRef *server) {
    deadline = HAPPlatformClockGetCurrent() + 300000;
    tick(0, server);
}
