#pragma once
// Pure, zero-fork, zero-allocation /proc resource guard for DVR + HomeKit coexistence.
// Prioritizes existing DVR recording, RTSP stability, and watchdog safety by shedding
// HomeKit media load gracefully before hitting hard CPU, memory, or Wi-Fi TX queue limits.
//
// Safety thresholds preserved verbatim:
// - Hard CPU >= 85% for two consecutive 5-second intervals
// - MemFree < 65536 KiB (64 MiB)
// - HAP RSS > 16384 KiB (16 MiB)
// - DVR TCP TX queue > 150000 bytes for two consecutive intervals
#include <arpa/inet.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

typedef enum {
    RG_LEVEL_NORMAL         = 0,
    RG_LEVEL_SHED_SECONDARY = 1, // Reject / tear down 2nd concurrent HomeKit stream
    RG_LEVEL_SHED_ALL       = 2  // Shed all HomeKit media streams; keep HAP control + Motion alive
} rg_level_t;

typedef struct {
    uint32_t sample_interval_ms; // Default 5000 ms (matches 2x5s safety window)
    uint32_t soft_cpu_pct;       // Default 75% (2 ticks -> shed 2nd stream)
    uint32_t hard_cpu_pct;       // Default 85% (2 ticks -> shed all streams)
    uint32_t recover_cpu_pct;    // Default 70%
    uint32_t soft_memfree_kb;    // Default 73728 KiB (72 MiB)
    uint32_t hard_memfree_kb;    // Default 65536 KiB (64 MiB)
    uint32_t hard_hap_rss_kb;    // Default 16384 KiB (16 MiB)
    uint32_t soft_dvr_txq_b;     // Default 100000 B (2 ticks -> shed 2nd stream)
    uint32_t hard_dvr_txq_b;     // Default 150000 B (2 ticks -> shed all streams)
    uint32_t recover_dvr_txq_b;  // Default 80000 B
    uint32_t cooldown_ms;        // Default 20000 ms before restoring Available after SHED_ALL
} rg_cfg_t;

typedef struct {
    uint64_t cpu_total;
    uint64_t cpu_idle;
    bool have_cpu;
    uint32_t mem_free_kb;
    bool have_mem;
    uint32_t hap_rss_kb;
    bool have_rss;
    uint32_t dvr_txq_bytes;
    int dvr_conns;
} rg_sample_t;

typedef struct {
    rg_cfg_t cfg;
    bool enabled;
    const char *proc_root;
    char dvr_hex_ip[10]; // Little-endian 8-hex-digit IPv4 for /proc/net/tcp ("" if unset)
    bool have_dvr_ip;

    bool have_prev_cpu;
    uint64_t prev_cpu_total;
    uint64_t prev_cpu_idle;
    uint64_t last_sample_ms;

    uint32_t last_cpu_pct;
    uint32_t last_mem_free_kb;
    uint32_t last_hap_rss_kb;
    uint32_t last_dvr_txq_b;

    int soft_cpu_streak;
    int hard_cpu_streak;
    int soft_txq_streak;
    int hard_txq_streak;

    rg_level_t level;
    uint64_t cooldown_until_ms;
    const char *last_reason;
} resource_guard_t;

typedef struct {
    bool sampled;
    bool level_changed;
    rg_level_t level;
    const char *reason;
} rg_decision_t;

static inline void rg_format_hex_ip(struct in_addr addr, char out[10]) {
    uint32_t h = ntohl(addr.s_addr);
    snprintf(out, 10, "%02X%02X%02X%02X",
             (unsigned)(h & 0xffu),
             (unsigned)((h >> 8) & 0xffu),
             (unsigned)((h >> 16) & 0xffu),
             (unsigned)((h >> 24) & 0xffu));
}

static inline void resource_guard_init(resource_guard_t *rg, const rg_cfg_t *cfg,
                                       const char *proc_root, bool has_dvr_ip,
                                       struct in_addr dvr_ip) {
    memset(rg, 0, sizeof *rg);
    if (cfg) {
        rg->cfg = *cfg;
    } else {
        rg->cfg.sample_interval_ms = 5000u;
        rg->cfg.soft_cpu_pct       = 75u;
        rg->cfg.hard_cpu_pct       = 85u;
        rg->cfg.recover_cpu_pct    = 70u;
        rg->cfg.soft_memfree_kb    = 73728u;
        rg->cfg.hard_memfree_kb    = 65536u;
        rg->cfg.hard_hap_rss_kb    = 16384u;
        rg->cfg.soft_dvr_txq_b     = 100000u;
        rg->cfg.hard_dvr_txq_b     = 150000u;
        rg->cfg.recover_dvr_txq_b  = 80000u;
        rg->cfg.cooldown_ms        = 20000u;
    }
    rg->proc_root = (proc_root && proc_root[0]) ? proc_root : "/proc";
    rg->have_dvr_ip = has_dvr_ip;
    if (has_dvr_ip)
        rg_format_hex_ip(dvr_ip, rg->dvr_hex_ip);
    rg->enabled = true;
    rg->level = RG_LEVEL_NORMAL;
    rg->last_reason = "normal";
}

static inline ssize_t rg_read_small_file(const char *path, char *buf, size_t cap) {
    if (!path || !buf || cap < 2)
        return -1;
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0)
        return -1;
    size_t got = 0;
    while (got + 1 < cap) {
        ssize_t n = read(fd, buf + got, cap - 1 - got);
        if (n <= 0)
            break;
        got += (size_t)n;
    }
    close(fd);
    buf[got] = '\0';
    return (ssize_t)got;
}

static inline bool rg_read_proc(const resource_guard_t *rg, rg_sample_t *s) {
    memset(s, 0, sizeof *s);
    char path[256];
    char buf[4096];

    // 1. /proc/stat -> cpu user nice sys idle iowait irq softirq
    snprintf(path, sizeof path, "%s/stat", rg->proc_root);
    if (rg_read_small_file(path, buf, sizeof buf) > 0) {
        if (strncmp(buf, "cpu ", 4) == 0) {
            unsigned long long u = 0, n = 0, sy = 0, id = 0, io = 0, irq = 0, sirq = 0;
            int cnt = sscanf(buf + 4, "%llu %llu %llu %llu %llu %llu %llu",
                             &u, &n, &sy, &id, &io, &irq, &sirq);
            if (cnt >= 4) {
                s->cpu_idle = id + io;
                s->cpu_total = u + n + sy + id + io + irq + sirq;
                s->have_cpu = true;
            }
        }
    }

    // 2. /proc/meminfo -> MemFree:
    snprintf(path, sizeof path, "%s/meminfo", rg->proc_root);
    if (rg_read_small_file(path, buf, sizeof buf) > 0) {
        const char *p = strstr(buf, "MemFree:");
        if (p) {
            unsigned long v = 0;
            if (sscanf(p + 8, "%lu", &v) == 1) {
                s->mem_free_kb = (uint32_t)v;
                s->have_mem = true;
            }
        }
    }

    // 3. /proc/self/status -> VmRSS:
    snprintf(path, sizeof path, "%s/self/status", rg->proc_root);
    if (rg_read_small_file(path, buf, sizeof buf) > 0) {
        const char *p = strstr(buf, "VmRSS:");
        if (p) {
            unsigned long v = 0;
            if (sscanf(p + 6, "%lu", &v) == 1) {
                s->hap_rss_kb = (uint32_t)v;
                s->have_rss = true;
            }
        }
    }

    // 4. Optional /proc/net/tcp -> established :022A (RTSP 554) connection to DVR IP
    if (rg->have_dvr_ip && rg->dvr_hex_ip[0]) {
        snprintf(path, sizeof path, "%s/net/tcp", rg->proc_root);
        if (rg_read_small_file(path, buf, sizeof buf) > 0) {
            char *line = strchr(buf, '\n'); // skip header
            while (line && line[1]) {
                line++;
                char *eol = strchr(line, '\n');
                if (eol) *eol = '\0';
                char sl[16], loc[32], rem[32], st[8], qs[32];
                if (sscanf(line, "%15s %31s %31s %7s %31s", sl, loc, rem, st, qs) == 5) {
                    const char *lport = strchr(loc, ':');
                    if (lport && strcasecmp(lport + 1, "022A") == 0 &&
                        strncasecmp(rem, rg->dvr_hex_ip, 8) == 0 && rem[8] == ':' &&
                        strcasecmp(st, "01") == 0) {
                        s->dvr_conns++;
                        unsigned long txq = strtoul(qs, NULL, 16);
                        if ((uint32_t)txq > s->dvr_txq_bytes)
                            s->dvr_txq_bytes = (uint32_t)txq;
                    }
                }
                if (!eol) break;
                line = eol;
            }
        }
    }

    return s->have_cpu || s->have_mem || s->have_rss;
}

static inline rg_decision_t resource_guard_evaluate(resource_guard_t *rg, const rg_sample_t *s,
                                                    uint64_t now_ms) {
    rg_decision_t dec = {true, false, rg->level, rg->last_reason};
    rg_level_t prev = rg->level;

    uint32_t cpu_pct = 0;
    bool cpu_valid = false;
    if (s->have_cpu) {
        if (rg->have_prev_cpu && s->cpu_total > rg->prev_cpu_total) {
            uint64_t dtot = s->cpu_total - rg->prev_cpu_total;
            uint64_t didle = (s->cpu_idle >= rg->prev_cpu_idle) ? (s->cpu_idle - rg->prev_cpu_idle) : 0;
            if (didle > dtot) didle = dtot;
            cpu_pct = (uint32_t)(((dtot - didle) * 100ull) / dtot);
            cpu_valid = true;
        }
        rg->prev_cpu_total = s->cpu_total;
        rg->prev_cpu_idle = s->cpu_idle;
        rg->have_prev_cpu = true;
    }
    if (cpu_valid)
        rg->last_cpu_pct = cpu_pct;
    if (s->have_mem)
        rg->last_mem_free_kb = s->mem_free_kb;
    if (s->have_rss)
        rg->last_hap_rss_kb = s->hap_rss_kb;
    rg->last_dvr_txq_b = s->dvr_txq_bytes;

    if (cpu_valid) {
        if (cpu_pct >= rg->cfg.hard_cpu_pct) rg->hard_cpu_streak++;
        else rg->hard_cpu_streak = 0;
        if (cpu_pct >= rg->cfg.soft_cpu_pct) rg->soft_cpu_streak++;
        else rg->soft_cpu_streak = 0;
    }

    if (rg->have_dvr_ip) {
        if (s->dvr_txq_bytes > rg->cfg.hard_dvr_txq_b) rg->hard_txq_streak++;
        else rg->hard_txq_streak = 0;
        if (s->dvr_txq_bytes >= rg->cfg.soft_dvr_txq_b) rg->soft_txq_streak++;
        else rg->soft_txq_streak = 0;
    }

    const char *hard_reason = NULL;
    if (rg->hard_cpu_streak >= 2)
        hard_reason = "cpu-hard";
    else if (s->have_mem && s->mem_free_kb < rg->cfg.hard_memfree_kb)
        hard_reason = "memfree-hard";
    else if (s->have_rss && s->hap_rss_kb > rg->cfg.hard_hap_rss_kb)
        hard_reason = "hap-rss-hard";
    else if (rg->hard_txq_streak >= 2)
        hard_reason = "dvr-txq-hard";

    const char *soft_reason = NULL;
    if (!hard_reason) {
        if (rg->soft_cpu_streak >= 2)
            soft_reason = "cpu-soft";
        else if (s->have_mem && s->mem_free_kb < rg->cfg.soft_memfree_kb)
            soft_reason = "memfree-soft";
        else if (rg->soft_txq_streak >= 2)
            soft_reason = "dvr-txq-soft";
    }

    if (hard_reason) {
        rg->level = RG_LEVEL_SHED_ALL;
        rg->cooldown_until_ms = now_ms + (uint64_t)rg->cfg.cooldown_ms;
        rg->last_reason = hard_reason;
    } else if (rg->level == RG_LEVEL_SHED_ALL) {
        bool cooled = (now_ms >= rg->cooldown_until_ms);
        bool cpu_ok = !cpu_valid || cpu_pct < rg->cfg.recover_cpu_pct;
        bool mem_ok = !s->have_mem || s->mem_free_kb >= rg->cfg.soft_memfree_kb;
        bool rss_ok = !s->have_rss || s->hap_rss_kb <= rg->cfg.hard_hap_rss_kb;
        bool txq_ok = !rg->have_dvr_ip || s->dvr_txq_bytes < rg->cfg.recover_dvr_txq_b;
        if (cooled && cpu_ok && mem_ok && rss_ok && txq_ok) {
            rg->level = RG_LEVEL_NORMAL;
            rg->last_reason = "recovered";
        }
    } else if (soft_reason) {
        rg->level = RG_LEVEL_SHED_SECONDARY;
        rg->last_reason = soft_reason;
    } else if (rg->level == RG_LEVEL_SHED_SECONDARY) {
        bool cpu_ok = !cpu_valid || cpu_pct < rg->cfg.recover_cpu_pct;
        bool mem_ok = !s->have_mem || s->mem_free_kb >= rg->cfg.soft_memfree_kb;
        bool txq_ok = !rg->have_dvr_ip || s->dvr_txq_bytes < rg->cfg.recover_dvr_txq_b;
        if (cpu_ok && mem_ok && txq_ok) {
            rg->level = RG_LEVEL_NORMAL;
            rg->last_reason = "recovered";
        }
    }

    dec.level = rg->level;
    dec.level_changed = (rg->level != prev);
    dec.reason = rg->last_reason;
    return dec;
}

static inline rg_decision_t resource_guard_tick(resource_guard_t *rg, uint64_t now_ms) {
    rg_decision_t noop = {false, false, rg ? rg->level : RG_LEVEL_NORMAL, rg ? rg->last_reason : "disabled"};
    if (!rg || !rg->enabled)
        return noop;
    if (rg->last_sample_ms > 0 && now_ms >= rg->last_sample_ms &&
        (now_ms - rg->last_sample_ms) < rg->cfg.sample_interval_ms)
        return noop;
    rg->last_sample_ms = now_ms ? now_ms : 1ull;
    rg_sample_t s;
    if (!rg_read_proc(rg, &s))
        return noop;
    return resource_guard_evaluate(rg, &s, now_ms);
}
