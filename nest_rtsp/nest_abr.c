#include "nest_abr.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

static uint32_t round_50k(uint32_t bps) {
    return ((bps + 25000u) / 50000u) * 50000u;
}

static uint32_t clamp_u32(uint32_t v, uint32_t lo, uint32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

uint32_t nest_abr_parse_hk_hint_kbps(const char *val) {
    if (!val) return 0;
    while (*val == ' ' || *val == '\t') val++;
    if (*val < '0' || *val > '9') return 0;
    char *end = NULL;
    unsigned long kbps = strtoul(val, &end, 10);
    if (!end || end == val) return 0;
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') end++;
    if (*end != '\0') return 0;
    if (kbps < 64ul || kbps > 4000ul) return 0;
    return (uint32_t)kbps;
}

nest_hk_mode_t nest_abr_parse_hk_mode(const char *val) {
    if (!val) return NEST_HK_MODE_NONE;
    while (*val == ' ' || *val == '\t') val++;
    const char *end = val;
    while (*end && *end != ' ' && *end != '\t' && *end != '\r' && *end != '\n') end++;
    size_t len = (size_t)(end - val);
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') end++;
    if (*end != '\0' || len == 0) return NEST_HK_MODE_NONE;
    if (len == 7 && strncasecmp(val, "preview", 7) == 0) return NEST_HK_MODE_PREVIEW;
    if (len == 6 && strncasecmp(val, "lowres", 6) == 0) return NEST_HK_MODE_LOW_RES;
    if (len == 11 && strncasecmp(val, "constrained", 11) == 0) return NEST_HK_MODE_CONSTRAINED;
    if (len == 4 && strncasecmp(val, "live", 4) == 0) return NEST_HK_MODE_LIVE;
    return NEST_HK_MODE_NONE;
}

const char *nest_abr_hk_mode_name(nest_hk_mode_t mode) {
    switch (mode) {
    case NEST_HK_MODE_PREVIEW:     return "preview";
    case NEST_HK_MODE_LOW_RES:     return "lowres";
    case NEST_HK_MODE_CONSTRAINED: return "constrained";
    case NEST_HK_MODE_LIVE:        return "live";
    default:                       return "none";
    }
}

void nest_abr_init(nest_abr_t *abr, bool enabled, uint32_t min_bps, uint32_t max_bps,
                   uint32_t start_bps, bool hk_enabled,
                   uint32_t hk_preview_kbps, uint32_t hk_live_kbps, uint32_t hk_talk_kbps) {
    memset(abr, 0, sizeof(*abr));
    abr->enabled = enabled && (max_bps > min_bps);
    abr->hk_enabled = hk_enabled;
    abr->min_bitrate = min_bps;
    abr->max_bitrate = max_bps;
    abr->start_bitrate = clamp_u32(start_bps, min_bps, max_bps);
    abr->cur_bitrate = abr->start_bitrate;

    uint32_t pv = hk_preview_kbps ? hk_preview_kbps * 1000u : HK_ABR_DEFAULT_PREVIEW_BPS;
    uint32_t lv = hk_live_kbps    ? hk_live_kbps    * 1000u : HK_ABR_DEFAULT_LIVE_BPS;
    uint32_t tk = hk_talk_kbps    ? hk_talk_kbps    * 1000u : HK_ABR_DEFAULT_TALK_BPS;

    abr->hk_preview_bps = round_50k(clamp_u32(pv, HK_ABR_MIN_FLOOR_BPS, max_bps));
    abr->hk_live_bps    = round_50k(clamp_u32(lv, HK_ABR_MIN_FLOOR_BPS, max_bps));
    abr->hk_talk_bps    = round_50k(clamp_u32(tk, HK_ABR_MIN_FLOOR_BPS, max_bps));
    if (abr->hk_talk_bps > abr->hk_live_bps)
        abr->hk_talk_bps = abr->hk_live_bps;
    abr->hk_constrained_bps = clamp_u32(abr->hk_talk_bps, abr->hk_preview_bps, abr->hk_live_bps);
}

static nest_abr_decision_t run_external_aimd(nest_abr_t *abr, bool any_tcp_playing,
                                             bool any_skipped, size_t max_queued,
                                             uint32_t now) {
    nest_abr_decision_t d = { false, abr->cur_bitrate, NULL, max_queued };

    if (!abr->enabled || abr->max_bitrate <= abr->min_bitrate) {
        abr->high_ticks = abr->mild_ticks = abr->clean_ticks = 0;
        return d;
    }

    if (!any_tcp_playing) {
        abr->high_ticks = abr->mild_ticks = abr->clean_ticks = 0;
        return d;
    }

    uint32_t next = abr->cur_bitrate;
    const char *reason = NULL;

    if (any_skipped || max_queued >= 128u * 1024u) {
        abr->clean_ticks = 0;
        abr->high_ticks = 0;
        abr->mild_ticks = 0;
        abr->hold_until_ms = now + 20000u;
        if (!abr->last_drop_ms || (now - abr->last_drop_ms) >= 2000u) {
            next = (abr->cur_bitrate * 7u) / 10u;
            if (next < abr->min_bitrate) next = abr->min_bitrate;
            abr->last_drop_ms = now;
            reason = any_skipped ? "frame-skip" : "spike-queue";
        }
    } else if (max_queued >= 80u * 1024u) {
        abr->clean_ticks = 0;
        abr->mild_ticks = 0;
        if (++abr->high_ticks >= 2) {
            abr->high_ticks = 0;
            abr->hold_until_ms = now + 20000u;
            if (!abr->last_drop_ms || (now - abr->last_drop_ms) >= 2000u) {
                next = (abr->cur_bitrate * 3u) / 4u;
                if (next < abr->min_bitrate) next = abr->min_bitrate;
                abr->last_drop_ms = now;
                reason = "high-queue";
            }
        }
    } else if (max_queued >= 40u * 1024u) {
        abr->clean_ticks = 0;
        abr->high_ticks = 0;
        if (++abr->mild_ticks >= 4) {
            abr->mild_ticks = 0;
            abr->hold_until_ms = now + 20000u;
            if (!abr->last_drop_ms || (now - abr->last_drop_ms) >= 2000u) {
                next = (abr->cur_bitrate * 85u) / 100u;
                if (next < abr->min_bitrate) next = abr->min_bitrate;
                abr->last_drop_ms = now;
                reason = "mild-queue";
            }
        }
    } else {
        abr->high_ticks = 0;
        abr->mild_ticks = 0;
        if (max_queued < 20u * 1024u && abr->cur_bitrate < abr->max_bitrate &&
            (!abr->hold_until_ms || (int32_t)(now - abr->hold_until_ms) >= 0)) {
            if (++abr->clean_ticks >= 30) {
                abr->clean_ticks = 0;
                next = abr->cur_bitrate + 150000u;
                if (next > abr->max_bitrate) next = abr->max_bitrate;
                reason = "clean-ramp";
            }
        } else if (max_queued >= 20u * 1024u) {
            abr->clean_ticks = 0;
        }
    }

    next = clamp_u32(round_50k(next), abr->min_bitrate, abr->max_bitrate);
    if (reason && next != abr->cur_bitrate) {
        d.changed = true;
        d.next_bitrate = next;
        d.reason = reason;
    }
    return d;
}

nest_abr_decision_t nest_abr_step(nest_abr_t *abr, const nest_abr_obs_t *obs, uint32_t now) {
    nest_abr_decision_t d = { false, abr->cur_bitrate, NULL, 0 };

    if (abr->last_tick_ms && (uint32_t)(now - abr->last_tick_ms) < 500u)
        return d;
    abr->last_tick_ms = now;

    /* When --homekit-abr is disabled, preserve 100% original ABR behavior identically. */
    if (!abr->hk_enabled) {
        size_t max_q = obs->ext_max_queued > obs->loop_max_queued ?
                       obs->ext_max_queued : obs->loop_max_queued;
        return run_external_aimd(abr, obs->ext_tcp_playing || obs->loop_tcp_playing,
                                 obs->ext_skipped || obs->loop_skipped, max_q, now);
    }

    /* 1. Zero active clients: clear transient counters and restore clean start_bitrate
     *    after HK_ABR_IDLE_RESET_MS so stale high/low bitrates never leak across sessions. */
    if (obs->ext_playing == 0 && obs->loop_playing == 0) {
        abr->high_ticks = abr->mild_ticks = abr->clean_ticks = 0;
        abr->hk_active = false;
        abr->last_talk_ms = 0;
        if (!abr->idle_since_ms) abr->idle_since_ms = now ? now : 1u;
        if (abr->cur_bitrate != abr->start_bitrate &&
            (uint32_t)(now - abr->idle_since_ms) >= HK_ABR_IDLE_RESET_MS) {
            d.changed = true;
            d.next_bitrate = abr->start_bitrate;
            d.reason = "idle-reset";
            d.report_queued = 0;
        }
        return d;
    }
    abr->idle_since_ms = 0;

    /* 2. External client present (alone or alongside HomeKit loopback):
     *    Shared H.264 encoder must prioritize normal external ABR policy immediately. */
    if (obs->ext_playing > 0) {
        bool was_hk = abr->hk_active;
        abr->hk_active = false;
        abr->last_talk_ms = 0;
        if (was_hk) {
            abr->high_ticks = abr->mild_ticks = abr->clean_ticks = 0;
            abr->hold_until_ms = 0;
            uint32_t restore = abr->start_bitrate;
            if (restore < abr->min_bitrate) restore = abr->min_bitrate;
            if (restore != abr->cur_bitrate) {
                d.changed = true;
                d.next_bitrate = clamp_u32(round_50k(restore), abr->min_bitrate, abr->max_bitrate);
                d.reason = "ext-client-restore";
                d.report_queued = obs->ext_max_queued;
                return d;
            }
        }
        /* Run standard external ABR using strictly external clients' queue pressure. */
        return run_external_aimd(abr, obs->ext_tcp_playing, obs->ext_skipped,
                                 obs->ext_max_queued, now);
    }

    /* 3. Standalone HomeKit loopback ONLY (ext_playing == 0 && loop_playing > 0):
     *    Never allow loopback TCP health (<20 KB) to ramp ABR toward 3 Mbps. */
    abr->hk_active = true;
    abr->clean_ticks = 0;

    if (obs->talk_active)
        abr->last_talk_ms = now ? now : 1u;

    bool in_talk_window = obs->talk_active ||
        (abr->last_talk_ms != 0 && (uint32_t)(now - abr->last_talk_ms) < HK_ABR_TALK_COOLDOWN_MS);

    uint32_t mode_target = abr->hk_live_bps;
    const char *mode_reason = "hk-live";
    if (obs->hk_mode == NEST_HK_MODE_PREVIEW) {
        mode_target = abr->hk_preview_bps;
        mode_reason = "hk-preview";
    } else if (obs->hk_mode == NEST_HK_MODE_LOW_RES) {
        mode_target = abr->hk_preview_bps;
        mode_reason = "hk-lowres";
    } else if (obs->hk_mode == NEST_HK_MODE_CONSTRAINED) {
        mode_target = abr->hk_constrained_bps;
        mode_reason = "hk-constrained";
    } else if (obs->hk_mode == NEST_HK_MODE_LIVE) {
        mode_target = abr->hk_live_bps;
        mode_reason = "hk-live";
    } else if (obs->hk_req_kbps > 0 && obs->hk_req_kbps <= HK_ABR_PREVIEW_THRESH_KBPS) {
        /* Legacy fallback when X-HomeKit-Mode is absent */
        mode_target = abr->hk_preview_bps;
        mode_reason = "hk-preview";
    }

    uint32_t target = mode_target;
    const char *reason = mode_reason;
    if (in_talk_window) {
        if (obs->hk_mode == NEST_HK_MODE_NONE || abr->hk_talk_bps < mode_target) {
            target = abr->hk_talk_bps;
            reason = obs->talk_active ? "hk-talk" : "hk-talk-hold";
        }
    }

    /* Respect loopback queue pressure if loopback ever backs up (floor 300 kbps). */
    if (obs->loop_skipped || obs->loop_max_queued >= 80u * 1024u) {
        uint32_t backed = round_50k((abr->cur_bitrate * 3u) / 4u);
        if (backed < HK_ABR_MIN_FLOOR_BPS) backed = HK_ABR_MIN_FLOOR_BPS;
        if (backed < target) {
            target = backed;
            reason = obs->loop_skipped ? "hk-loop-skip" : "hk-loop-queue";
        }
        abr->hold_until_ms = now + 10000u;
    }

    target = clamp_u32(round_50k(target), HK_ABR_MIN_FLOOR_BPS, abr->hk_live_bps);
    if (target > abr->max_bitrate) target = abr->max_bitrate;

    if (target == abr->cur_bitrate)
        return d;

    /* Immediate drop if encoder is stuck above standalone live ceiling (e.g. 2,850 kbps)
     * or if entering active Talk; otherwise enforce minimum dwell to prevent oscillation. */
    bool urgent_drop = (abr->cur_bitrate > abr->hk_live_bps && target < abr->cur_bitrate) ||
                       (obs->talk_active && target < abr->cur_bitrate);
    bool rising_blocked = (target > abr->cur_bitrate) &&
                          (abr->hold_until_ms && (int32_t)(now - abr->hold_until_ms) < 0);
    if (rising_blocked)
        return d;

    if (!urgent_drop && abr->last_hk_change_ms &&
        (uint32_t)(now - abr->last_hk_change_ms) < HK_ABR_MIN_STEP_DWELL_MS)
        return d;

    abr->last_hk_change_ms = now ? now : 1u;
    d.changed = true;
    d.next_bitrate = target;
    d.reason = reason;
    d.report_queued = obs->loop_max_queued;
    return d;
}
