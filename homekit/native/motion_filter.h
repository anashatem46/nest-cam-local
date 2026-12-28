#pragma once
// Pure, zero-allocation, monotonic-clock HomeKit motion event filter and health tracker.
// Consumes raw transitions from /tmp/nest_motion.state (produced at 6 Hz by nest_rtsp
// even when zero RTSP clients are connected) and optional /tmp/night_vision.status.
// Prevents Apple Home notification spam via configurable debounce, hold, cooldown,
// IR day/night transition suppression, and restart/ENOENT fault recovery.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    uint32_t debounce_ms;    // Raw active must persist >= debounce_ms before false->true (0 = immediate)
    uint32_t hold_ms;        // Keep MotionDetected=true >= hold_ms after last raw active=true (0 = immediate clear)
    uint32_t cooldown_ms;    // Minimum interval between consecutive false->true triggers (0 = no cooldown)
    uint32_t ir_suppress_ms; // Suppress false->true across day<->night IR transitions (0 = disabled)
    uint32_t clear_stale_ms; // Clear stuck MotionDetected=true if state file missing/bad >= clear_stale_ms (default 3000)
    uint32_t fault_ms;       // Mark StatusActive=false, StatusFault=1 if missing/bad >= fault_ms (default 5000)
} motion_filter_cfg_t;

typedef struct {
    motion_filter_cfg_t cfg;
    bool initialized;
    bool ever_valid;
    bool raw_active;
    bool reported_active;
    bool sensor_active;
    bool sensor_fault;

    bool have_candidate;
    uint64_t candidate_since_ms;
    uint64_t last_raw_active_ms;
    uint64_t last_trigger_ms;
    bool have_triggered;

    bool have_missing_since;
    uint64_t missing_since_ms;

    bool have_nv;
    bool nv_night;
    uint64_t ir_suppress_until_ms;

    uint32_t triggers;
    uint32_t suppressed_cooldown;
    uint32_t suppressed_ir;
    uint32_t cleared_stale;
} motion_filter_t;

typedef struct {
    bool motion_changed;
    bool active_changed;
    bool fault_changed;
} motion_filter_step_t;

static inline void motion_filter_init(motion_filter_t *f, const motion_filter_cfg_t *cfg) {
    memset(f, 0, sizeof *f);
    if (cfg)
        f->cfg = *cfg;
    if (f->cfg.clear_stale_ms == 0)
        f->cfg.clear_stale_ms = 3000u;
    if (f->cfg.fault_ms == 0)
        f->cfg.fault_ms = 5000u;
    f->sensor_active = false;
    f->sensor_fault = false;
    f->initialized = true;
}

// Parse "state=night" or "state=day" from /tmp/night_vision.status without heap allocation.
static inline bool motion_parse_nv_status(const char *buf, size_t len, bool *is_night) {
    if (!buf || !len || !is_night)
        return false;
    char tmp[256];
    size_t cp = len < sizeof(tmp) - 1 ? len : sizeof(tmp) - 1;
    memcpy(tmp, buf, cp);
    tmp[cp] = '\0';
    const char *p = strstr(tmp, "state=");
    if (!p)
        return false;
    p += 6;
    if (strncmp(p, "night", 5) == 0 && (p[5] == '\0' || p[5] == ' ' || p[5] == '\n' || p[5] == '\r')) {
        *is_night = true;
        return true;
    }
    if (strncmp(p, "day", 3) == 0 && (p[3] == '\0' || p[3] == ' ' || p[3] == '\n' || p[3] == '\r')) {
        *is_night = false;
        return true;
    }
    return false;
}

// Update day/night state from /tmp/night_vision.status; arms IR transition suppression on edge.
static inline void motion_filter_observe_nv(motion_filter_t *f, bool nv_valid, bool nv_night, uint64_t now_ms) {
    if (!f || !nv_valid)
        return;
    if (f->have_nv && f->nv_night != nv_night && f->cfg.ir_suppress_ms > 0) {
        f->ir_suppress_until_ms = now_ms + (uint64_t)f->cfg.ir_suppress_ms;
    }
    f->have_nv = true;
    f->nv_night = nv_night;
}

// Advance motion state machine with latest poll result (file_valid + raw_active) at monotonic now_ms.
static inline motion_filter_step_t motion_filter_step(motion_filter_t *f, bool file_valid,
                                                      bool raw_active, uint64_t now_ms) {
    motion_filter_step_t out = {false, false, false};
    if (!f || !f->initialized)
        return out;

    bool prev_motion = f->reported_active;
    bool prev_active = f->sensor_active;
    bool prev_fault = f->sensor_fault;

    if (!file_valid) {
        if (!f->have_missing_since) {
            f->have_missing_since = true;
            f->missing_since_ms = now_ms;
        }
        uint64_t missing_dur = (now_ms >= f->missing_since_ms) ? (now_ms - f->missing_since_ms) : 0;
        f->have_candidate = false;
        // Clear stuck MotionDetected=true if producer restarted / unlinked state file.
        if (f->reported_active && missing_dur >= f->cfg.clear_stale_ms) {
            f->reported_active = false;
            f->raw_active = false;
            f->cleared_stale++;
        }
        // Mark sensor fault / inactive if missing/corrupt persists beyond fault_ms.
        if (missing_dur >= f->cfg.fault_ms) {
            f->sensor_active = false;
            f->sensor_fault = true;
        }
    } else {
        f->have_missing_since = false;
        f->ever_valid = true;
        f->sensor_active = true;
        f->sensor_fault = false;
        f->raw_active = raw_active;

        bool ir_suppressed = (f->ir_suppress_until_ms > 0 && now_ms < f->ir_suppress_until_ms);

        if (raw_active) {
            f->last_raw_active_ms = now_ms;
            if (!f->reported_active) {
                if (ir_suppressed) {
                    f->have_candidate = false;
                    f->suppressed_ir++;
                } else {
                    if (!f->have_candidate) {
                        f->have_candidate = true;
                        f->candidate_since_ms = now_ms;
                    }
                    uint64_t cand_dur = (now_ms >= f->candidate_since_ms)
                                            ? (now_ms - f->candidate_since_ms)
                                            : 0;
                    if (cand_dur >= f->cfg.debounce_ms) {
                        bool in_cooldown = f->have_triggered && f->cfg.cooldown_ms > 0 &&
                                           now_ms >= f->last_trigger_ms &&
                                           (now_ms - f->last_trigger_ms) < f->cfg.cooldown_ms;
                        if (in_cooldown) {
                            f->suppressed_cooldown++;
                        } else {
                            f->reported_active = true;
                            f->have_triggered = true;
                            f->last_trigger_ms = now_ms;
                            f->triggers++;
                        }
                    }
                }
            }
        } else {
            f->have_candidate = false;
            if (f->reported_active) {
                uint64_t quiet_dur = (now_ms >= f->last_raw_active_ms)
                                         ? (now_ms - f->last_raw_active_ms)
                                         : 0;
                if (quiet_dur >= f->cfg.hold_ms) {
                    f->reported_active = false;
                }
            }
        }
    }

    out.motion_changed = (f->reported_active != prev_motion);
    out.active_changed = (f->sensor_active != prev_active);
    out.fault_changed = (f->sensor_fault != prev_fault);
    return out;
}
