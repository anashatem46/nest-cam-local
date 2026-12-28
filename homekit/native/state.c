#include "HAP+KeyValueStoreDomains.h"
#include "HAPAccessorySetup.h"
#include "HAPCrypto.h"
#include "HAPPlatformKeyValueStore+Init.h"
#include "HAPPlatformKeyValueStore+SDKDomains.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/sha512.h"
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
#define NATIVE_SEED_BYTES 64u

struct in_addr bind_ip;
uint16_t native_port = NATIVE_HAP_PORT;
char native_serial[13];
char native_name[32] = "Nest Native Cam";
const char *native_rtsp_conf;
const char *native_motion_file;
const char *native_nv_status_file;
uint32_t native_motion_debounce_ms;
uint32_t native_motion_hold_ms;
uint32_t native_motion_cooldown_ms;
bool native_half_duplex_talk;
bool native_burst_talk;
bool native_rtsp_1080p;
bool native_audio_16k_only;
bool native_resource_guard;
bool native_has_dvr_ip;
struct in_addr native_dvr_ip;
const char *native_guard_proc;
uint32_t native_guard_interval_ms;
uint32_t native_guard_cooldown_ms;
static int dir = -1;
static int orig_cwd = -1;
static bool initialize, enroll, show_setup_id;
static const char *seed_file_path;
static bool has_host_seed;
static uint8_t host_seed_buf[NATIVE_SEED_BYTES];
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

static mbedtls_entropy_context g_ent;
static mbedtls_ctr_drbg_context g_rng;
static bool g_rng_ready;
static struct {
    bool armed;
    bool initial_consumed;
    uint8_t initial[NATIVE_SEED_BYTES];
    uint8_t ratchet[64];
} g_seed_src;

static void zeroize_pending_host_seed(void) {
    mbedtls_platform_zeroize(host_seed_buf, sizeof host_seed_buf);
    has_host_seed = false;
}

static void native_rng_cleanup(void) {
    zeroize_pending_host_seed();
    mbedtls_platform_zeroize(&g_seed_src, sizeof g_seed_src);
    if (g_rng_ready) {
        mbedtls_ctr_drbg_free(&g_rng);
        mbedtls_entropy_free(&g_ent);
        g_rng_ready = false;
    }
}

static void require(bool ok, const char *reason) {
    if (!ok) {
        native_rng_cleanup();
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
        n -= (size_t)r;
        p = (char *)p + r;
    }
    require(!close(fd), "close");
}

static bool write_all_fd(int fd, const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    while (n) {
        ssize_t w = write(fd, b, n);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return false;
        b += (size_t)w;
        n -= (size_t)w;
    }
    return true;
}

static bool is_degenerate_seed(const uint8_t *b, size_t n) {
    if (!b || n < NATIVE_SEED_BYTES)
        return true;
    uint8_t first = b[0];
    uint8_t diff = 0;
    uint8_t nonzero = 0;
    for (size_t i = 0; i < n; ++i) {
        diff |= (uint8_t)(b[i] ^ first);
        nonzero |= b[i];
    }
    return nonzero == 0 || diff == 0;
}

static bool read_seed_file_at(int base_fd, const char *path, uint8_t out[NATIVE_SEED_BYTES]) {
    if (base_fd < 0 || !path || !path[0])
        return false;
    int fd = openat(base_fd, path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
        st.st_uid != geteuid() || (st.st_mode & 0777) != 0600 || st.st_size != NATIVE_SEED_BYTES) {
        if (fd >= 0)
            close(fd);
        return false;
    }
    size_t got = 0;
    while (got < NATIVE_SEED_BYTES) {
        ssize_t r = read(fd, out + got, NATIVE_SEED_BYTES - got);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0) {
            close(fd);
            mbedtls_platform_zeroize(out, NATIVE_SEED_BYTES);
            return false;
        }
        got += (size_t)r;
    }
    if (close(fd) != 0 || is_degenerate_seed(out, NATIVE_SEED_BYTES)) {
        mbedtls_platform_zeroize(out, NATIVE_SEED_BYTES);
        return false;
    }
    return true;
}

static bool consume_seed_file_at(int base_fd, const char *path) {
    if (base_fd < 0 || !path || !path[0])
        return false;
    // Best-effort zero-overwrite in place before mandatory unlink.
    int fd = openat(base_fd, path, O_WRONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd >= 0) {
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
            st.st_uid == geteuid() && st.st_size == NATIVE_SEED_BYTES) {
            uint8_t zeros[NATIVE_SEED_BYTES];
            memset(zeros, 0, sizeof zeros);
            (void)write_all_fd(fd, zeros, sizeof zeros);
            (void)fsync(fd);
        }
        (void)close(fd);
    }
    return unlinkat(base_fd, path, 0) == 0;
}

static bool commit_drbg_seed(const uint8_t seed[NATIVE_SEED_BYTES]) {
    int fd = open("drbg.seed.new", O_CREAT | O_TRUNC | O_NOFOLLOW | O_WRONLY, 0600);
    if (fd < 0)
        return false;
    bool ok = write_all_fd(fd, seed, NATIVE_SEED_BYTES) && !fsync(fd);
    if (close(fd) != 0)
        ok = false;
    if (!ok || rename("drbg.seed.new", "drbg.seed") != 0 || fsync(dir) != 0) {
        (void)unlink("drbg.seed.new");
        return false;
    }
    return true;
}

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
            if (timeout_ms <= 0)
                return -1;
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

static bool read_chr_device(const char *dev, uint8_t *out, size_t n, int timeout_ms) {
    int fd = open(dev, O_RDONLY | O_NONBLOCK);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode)) {
        if (fd >= 0)
            close(fd);
        return false;
    }
    int rc = native_read_entropy_fd(fd, out, n, timeout_ms);
    if (close(fd) != 0)
        return false;
    return rc == 0;
}

static size_t read_dev_random_opportunistic(uint8_t *out, size_t max_n) {
    int fd = open("/dev/random", O_RDONLY | O_NONBLOCK);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode)) {
        if (fd >= 0)
            close(fd);
        return 0;
    }
    ssize_t r = read(fd, out, max_n);
    (void)close(fd);
    return r > 0 ? (size_t)r : 0;
}

static int weak_os_entropy_source(void *data, unsigned char *output, size_t len, size_t *olen) {
    (void)data;
    *olen = 0;
    if (!len)
        return 0;
#ifdef __APPLE__
    arc4random_buf(output, len);
    *olen = len;
    return 0;
#else
    if (!read_chr_device("/dev/urandom", output, len, 1000))
        return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    *olen = len;
    return 0;
#endif
}

#ifdef __APPLE__
static int strong_os_entropy_source(void *data, unsigned char *output, size_t len, size_t *olen) {
    (void)data;
    arc4random_buf(output, len);
    *olen = len;
    return 0;
}
#else
static int strong_os_entropy_source(void *data, unsigned char *output, size_t len, size_t *olen) {
    (void)data;
    *olen = 0;
    if (!read_chr_device("/dev/random", output, len, 10000))
        return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    *olen = len;
    return 0;
}
#endif

// Forward-secure strong entropy source backed by an explicit validated 64-byte CSPRNG seed.
// First poll consumes and zeroizes the input seed; any subsequent CTR-DRBG automatic reseed
// derives fresh output by ratcheting a SHA-512 state mixed with OS urandom, opportunistic
// /dev/random, and monotonic clock jitter.
static int seeded_entropy_source(void *data, unsigned char *output, size_t len, size_t *olen) {
    (void)data;
    *olen = 0;
    if (!g_seed_src.armed || len < NATIVE_SEED_BYTES)
        return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;

    if (!g_seed_src.initial_consumed) {
        memcpy(output, g_seed_src.initial, NATIVE_SEED_BYTES);
        mbedtls_sha512_context sha;
        mbedtls_sha512_init(&sha);
        bool ok = !mbedtls_sha512_starts_ret(&sha, 0) &&
                  !mbedtls_sha512_update_ret(&sha, g_seed_src.initial, NATIVE_SEED_BYTES) &&
                  !mbedtls_sha512_update_ret(&sha, (const unsigned char *)"nest-drbg-ratchet-v1", 20) &&
                  !mbedtls_sha512_finish_ret(&sha, g_seed_src.ratchet);
        mbedtls_sha512_free(&sha);
        mbedtls_platform_zeroize(g_seed_src.initial, sizeof g_seed_src.initial);
        g_seed_src.initial_consumed = true;
        if (!ok)
            return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
        *olen = NATIVE_SEED_BYTES;
        return 0;
    }

    // Automatic reseed path: mix forward-ratcheted state + OS urandom + opportunistic /dev/random + clock
    uint8_t mix[32];
    size_t mix_len = 0;
    if (weak_os_entropy_source(NULL, mix, sizeof mix, &mix_len) != 0 || mix_len != sizeof mix) {
        mbedtls_platform_zeroize(mix, sizeof mix);
        return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    }
    uint8_t opp[32];
    size_t opp_len = read_dev_random_opportunistic(opp, sizeof opp);
    struct timespec mono = {0, 0};
    (void)clock_gettime(CLOCK_MONOTONIC, &mono);

    uint8_t next_ratchet[64];
    mbedtls_sha512_context sha;
    mbedtls_sha512_init(&sha);
    bool ok = !mbedtls_sha512_starts_ret(&sha, 0) &&
              !mbedtls_sha512_update_ret(&sha, g_seed_src.ratchet, sizeof g_seed_src.ratchet) &&
              !mbedtls_sha512_update_ret(&sha, mix, sizeof mix) &&
              !mbedtls_sha512_update_ret(&sha, opp, opp_len) &&
              !mbedtls_sha512_update_ret(&sha, (const unsigned char *)&mono, sizeof mono) &&
              !mbedtls_sha512_update_ret(&sha, (const unsigned char *)"out", 3) &&
              !mbedtls_sha512_finish_ret(&sha, output);
    mbedtls_sha512_free(&sha);

    if (ok) {
        mbedtls_sha512_init(&sha);
        ok = !mbedtls_sha512_starts_ret(&sha, 0) &&
             !mbedtls_sha512_update_ret(&sha, g_seed_src.ratchet, sizeof g_seed_src.ratchet) &&
             !mbedtls_sha512_update_ret(&sha, mix, sizeof mix) &&
             !mbedtls_sha512_update_ret(&sha, opp, opp_len) &&
             !mbedtls_sha512_update_ret(&sha, (const unsigned char *)"nxt", 3) &&
             !mbedtls_sha512_finish_ret(&sha, next_ratchet);
        mbedtls_sha512_free(&sha);
    }
    if (ok) {
        memcpy(g_seed_src.ratchet, next_ratchet, sizeof g_seed_src.ratchet);
        *olen = NATIVE_SEED_BYTES;
    }
    mbedtls_platform_zeroize(mix, sizeof mix);
    mbedtls_platform_zeroize(opp, sizeof opp);
    mbedtls_platform_zeroize(next_ratchet, sizeof next_ratchet);
    return ok ? 0 : MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
}

static void native_rng_init(bool use_explicit_seed, uint8_t *seed_bytes) {
    if (g_rng_ready)
        return;

    static bool atexit_done;
    if (!atexit_done) {
        (void)atexit(native_rng_cleanup);
        atexit_done = true;
    }

    mbedtls_entropy_init(&g_ent);
    mbedtls_ctr_drbg_init(&g_rng);

    if (use_explicit_seed) {
        require(seed_bytes && !is_degenerate_seed(seed_bytes, NATIVE_SEED_BYTES), "invalid seed");
        memset(&g_seed_src, 0, sizeof g_seed_src);
        memcpy(g_seed_src.initial, seed_bytes, NATIVE_SEED_BYTES);
        mbedtls_platform_zeroize(seed_bytes, NATIVE_SEED_BYTES);
        g_seed_src.armed = true;
        g_seed_src.initial_consumed = false;
        require(!mbedtls_entropy_add_source(&g_ent, seeded_entropy_source, &g_seed_src,
                                            NATIVE_SEED_BYTES, MBEDTLS_ENTROPY_SOURCE_STRONG),
                "entropy source");
        require(!mbedtls_entropy_add_source(&g_ent, weak_os_entropy_source, NULL,
                                            32, MBEDTLS_ENTROPY_SOURCE_WEAK),
                "mixing source");
    } else {
        require(!mbedtls_entropy_add_source(&g_ent, strong_os_entropy_source, NULL,
                                            48, MBEDTLS_ENTROPY_SOURCE_STRONG),
                "os entropy source");
    }

    // Personalization: domain tag + timestamps + PID + any opportunistic /dev/random bytes.
    struct {
        char tag[16];
        struct timespec mono;
        struct timespec real;
        pid_t pid;
        uint8_t opp[32];
        size_t opp_len;
    } pers;
    memset(&pers, 0, sizeof pers);
    memcpy(pers.tag, "nest-hap-drbg-1", 15);
    (void)clock_gettime(CLOCK_MONOTONIC, &pers.mono);
    (void)clock_gettime(CLOCK_REALTIME, &pers.real);
    pers.pid = getpid();
    pers.opp_len = read_dev_random_opportunistic(pers.opp, sizeof pers.opp);

    int rc = mbedtls_ctr_drbg_seed(&g_rng, mbedtls_entropy_func, &g_ent,
                                   (const unsigned char *)&pers, sizeof pers);
    mbedtls_platform_zeroize(&pers, sizeof pers);
    if (rc != 0) {
        mbedtls_ctr_drbg_free(&g_rng);
        mbedtls_entropy_free(&g_ent);
        require(false, "random seed");
    }
    g_rng_ready = true;

    // Rotate persisted drbg.seed immediately so no two boots ever reuse seed material.
    if (use_explicit_seed) {
        uint8_t next_seed[NATIVE_SEED_BYTES];
        int grc = mbedtls_ctr_drbg_random(&g_rng, next_seed, sizeof next_seed);
        bool ok = (grc == 0) && !is_degenerate_seed(next_seed, sizeof next_seed) &&
                  commit_drbg_seed(next_seed);
        mbedtls_platform_zeroize(next_seed, sizeof next_seed);
        require(ok, "cannot commit drbg seed");
    }
}

void HAPPlatformRandomNumberFill(void *bytes, size_t n) {
    if (!g_rng_ready)
        native_rng_init(false, NULL);
    require(!mbedtls_ctr_drbg_random(&g_rng, bytes, n), "random generation");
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

static uint32_t parse_u32_range(const char *s, uint32_t lo, uint32_t hi, const char *err) {
    require(s && s[0] >= '0' && s[0] <= '9', err);
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    require(end && *end == '\0' && v >= lo && v <= hi, err);
    return (uint32_t)v;
}

static bool is_private_ipv4(struct in_addr addr) {
    uint32_t ip = ntohl(addr.s_addr);
    return ip == 0x7f000001u || (ip >> 24) == 10u || (ip >> 20) == 0xac1u || (ip >> 16) == 0xc0a8u;
}

static void set_accessory_name(const char *s) {
    require(s && s[0], "invalid --name");
    size_t n = strlen(s);
    require(n < sizeof native_name, "name too long");
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)s[i];
        require(c >= 0x20 && c <= 0x7e, "non-printable --name");
    }
    memcpy(native_name, s, n + 1);
}

void native_open(int argc, char **argv) {
    require(argc >= 3,
            "usage: nest-hap NEW_DIRECTORY --init [--seed-file FILE] | DIRECTORY --show-setup-id | DIRECTORY PRIVATE_IPV4 [--enroll] [--rtsp FILE [--rtsp-1080p]] [--motion-file FILE] [--nv-status-file FILE] [--motion-debounce-ms MS] [--motion-hold-ms MS] [--motion-cooldown-ms MS] [--resource-guard] [--dvr-ip IPV4] [--name NAME] [--seed-file FILE] [--half-duplex-talk] [--burst-talk] [--audio-16k-only]");
    umask(077);
    require(!setrlimit(RLIMIT_CORE, &(struct rlimit){0, 0}), "core limit");
    initialize = !strcmp(argv[2], "--init");
    show_setup_id = !strcmp(argv[2], "--show-setup-id");
    if (initialize) {
        for (int i = 3; i < argc; ++i) {
            if (!strcmp(argv[i], "--seed-file") && i + 1 < argc) {
                require(!seed_file_path, "duplicate --seed-file");
                seed_file_path = argv[++i];
            } else {
                require(false, "unknown or incomplete option");
            }
        }
    } else if (show_setup_id) {
        require(argc == 3, "unexpected arguments with --show-setup-id");
    } else {
        for (int i = 3; i < argc; ++i) {
            if (!strcmp(argv[i], "--enroll")) {
                enroll = true;
            } else if (!strcmp(argv[i], "--rtsp") && i + 1 < argc) {
                native_rtsp_conf = argv[++i];
            } else if (!strcmp(argv[i], "--motion-file") && i + 1 < argc) {
                native_motion_file = argv[++i];
            } else if (!strcmp(argv[i], "--nv-status-file") && i + 1 < argc) {
                native_nv_status_file = argv[++i];
            } else if (!strcmp(argv[i], "--motion-debounce-ms") && i + 1 < argc) {
                native_motion_debounce_ms = parse_u32_range(argv[++i], 0, 30000, "invalid --motion-debounce-ms");
            } else if (!strcmp(argv[i], "--motion-hold-ms") && i + 1 < argc) {
                native_motion_hold_ms = parse_u32_range(argv[++i], 0, 300000, "invalid --motion-hold-ms");
            } else if (!strcmp(argv[i], "--motion-cooldown-ms") && i + 1 < argc) {
                native_motion_cooldown_ms = parse_u32_range(argv[++i], 0, 600000, "invalid --motion-cooldown-ms");
            } else if (!strcmp(argv[i], "--resource-guard")) {
                native_resource_guard = true;
            } else if (!strcmp(argv[i], "--dvr-ip") && i + 1 < argc) {
                require(inet_pton(AF_INET, argv[++i], &native_dvr_ip) == 1 && is_private_ipv4(native_dvr_ip),
                        "private IPv4 required for --dvr-ip");
                native_has_dvr_ip = true;
            } else if (!strcmp(argv[i], "--guard-proc") && i + 1 < argc) {
                native_guard_proc = argv[++i];
            } else if (!strcmp(argv[i], "--guard-interval-ms") && i + 1 < argc) {
                native_guard_interval_ms = parse_u32_range(argv[++i], 100, 60000, "invalid --guard-interval-ms");
            } else if (!strcmp(argv[i], "--guard-cooldown-ms") && i + 1 < argc) {
                native_guard_cooldown_ms = parse_u32_range(argv[++i], 200, 300000, "invalid --guard-cooldown-ms");
            } else if (!strcmp(argv[i], "--name") && i + 1 < argc) {
                set_accessory_name(argv[++i]);
            } else if (!strcmp(argv[i], "--seed-file") && i + 1 < argc) {
                require(!seed_file_path, "duplicate --seed-file");
                seed_file_path = argv[++i];
            } else if (!strcmp(argv[i], "--half-duplex-talk")) {
                native_half_duplex_talk = true;
            } else if (!strcmp(argv[i], "--burst-talk")) {
                native_burst_talk = true;
            } else if (!strcmp(argv[i], "--rtsp-1080p")) {
                native_rtsp_1080p = true;
            } else if (!strcmp(argv[i], "--audio-16k-only")) {
                native_audio_16k_only = true;
            } else {
                require(false, "unknown or incomplete option");
            }
        }
    }

    require(!native_rtsp_1080p || native_rtsp_conf, "--rtsp-1080p requires --rtsp");
    orig_cwd = open(".", O_RDONLY | O_DIRECTORY);
    require(orig_cwd >= 0, "working directory");

    // Validate and read explicit --seed-file BEFORE creating/modifying any state directory.
    if (seed_file_path) {
        require(read_seed_file_at(orig_cwd, seed_file_path, host_seed_buf),
                "invalid or unsafe seed file");
        has_host_seed = true;
    }

    if (initialize)
        require(!mkdir(argv[1], 0700), "need a new directory");
    dir = open(argv[1], O_DIRECTORY | O_NOFOLLOW | O_RDONLY);
    struct stat st;
    require(dir >= 0 && !fstat(dir, &st) && st.st_uid == geteuid() && (st.st_mode & 0777) == 0700 &&
                !flock(dir, show_setup_id ? (LOCK_SH | LOCK_NB) : (LOCK_EX | LOCK_NB)) && !fchdir(dir),
            "unsafe or busy private directory");
    if (initialize)
        return;

    if (!show_setup_id) {
        require(inet_pton(AF_INET, argv[2], &bind_ip) == 1 && is_private_ipv4(bind_ip),
                "private IPv4 required");
    }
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

    if (show_setup_id) {
        Entry *sid_e = find(kSDKKeyValueStoreDomain_Provisioning,
                            kSDKKeyValueStoreKey_Provisioning_SetupID);
        require(sid_e && sid_e->length >= 4, "missing setup id");
        char sid_str[5];
        memcpy(sid_str, sid_e->value, 4);
        sid_str[4] = '\0';
        unsigned pairings = 0;
        for (size_t i = 0; i < 48; ++i)
            if (state.entries[i].used && state.entries[i].domain == kHAPKeyValueStoreDomain_Pairings)
                pairings++;
        printf("serial=%s setup_id=%s pairings=%u\n", native_serial, sid_str, pairings);
        if (orig_cwd >= 0) close(orig_cwd);
        exit(0);
    }

    // Clean up any leftover atomic temp seed file from an interrupted prior rotation.
    (void)unlink("drbg.seed.new");

    if (has_host_seed) {
        native_rng_init(true, host_seed_buf);
        has_host_seed = false;
        require(consume_seed_file_at(orig_cwd, seed_file_path), "cannot consume seed file");
    } else {
        // Check for a persisted rotated seed inside the private 0700 state directory.
        struct stat sst;
        if (lstat("drbg.seed", &sst) == 0) {
            uint8_t persisted[NATIVE_SEED_BYTES];
            require(read_seed_file_at(dir, "drbg.seed", persisted), "invalid or unsafe drbg seed");
            native_rng_init(true, persisted);
        } else {
            require(errno == ENOENT, "cannot inspect drbg seed");
            native_rng_init(false, NULL);
        }
    }
    (void)close(orig_cwd);
    orig_cwd = -1;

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
    if (has_host_seed) {
        native_rng_init(true, host_seed_buf);
        has_host_seed = false;
    } else {
        native_rng_init(false, NULL);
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
    if (seed_file_path) {
        if (!consume_seed_file_at(orig_cwd, seed_file_path)) {
            (void)unlink("state");
            (void)unlink("drbg.seed");
            require(false, "cannot consume seed file");
        }
    }
    if (orig_cwd >= 0) {
        (void)close(orig_cwd);
        orig_cwd = -1;
    }
    puts(code.stringValue);
    native_rng_cleanup();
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
        if (HAPAccessoryServerGetState(server) == kHAPAccessoryServerState_Running)
            HAPAccessoryServerStop(server);
        if (HAPAccessoryServerGetState(server) == kHAPAccessoryServerState_Idle) {
            HAPPlatformRunLoopStop();
            return;
        }
        HAPPlatformTimerRef next;
        require(!HAPPlatformTimerRegister(&next, HAPPlatformClockGetCurrent() + 50, tick, ctx), "timer");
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
