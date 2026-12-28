#ifndef NEST_ABR_H
#define NEST_ABR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Standalone HomeKit loopback bitrate tiers (all configurable via CLI; defaults are
 * initial experimental benchmark candidates, active ONLY when --homekit-abr is set
 * and zero external non-loopback RTSP clients are playing). */
#define HK_ABR_MIN_FLOOR_BPS        300000u
#define HK_ABR_DEFAULT_PREVIEW_BPS  400000u  /* Candidate: 300-500 kbps (vbr <= 200) */
#define HK_ABR_DEFAULT_LIVE_BPS     900000u  /* Candidate: 800-1000 kbps (1080p live) */
#define HK_ABR_DEFAULT_TALK_BPS     700000u  /* Candidate: 600-800 kbps (active Talk) */
#define HK_ABR_PREVIEW_THRESH_KBPS  200u     /* Apple Home preview sends ~132 kbps; live ~299+ */
#define HK_ABR_TALK_COOLDOWN_MS     5000u    /* Prevent oscillation across short Talk bursts */
#define HK_ABR_IDLE_RESET_MS        5000u    /* Clear stale bitrate after all clients leave */
#define HK_ABR_MIN_STEP_DWELL_MS    1500u    /* Minimum dwell between non-emergency HK steps */

typedef enum {
    NEST_HK_MODE_NONE        = 0, /* Legacy client without X-HomeKit-Mode (falls back to hk_req_kbps<=200) */
    NEST_HK_MODE_PREVIEW     = 1, /* Initial thumbnail preview -> hk_preview_bps */
    NEST_HK_MODE_LOW_RES     = 2, /* Mid-stream controller resolution downgrade (<=640px) -> hk_preview_bps */
    NEST_HK_MODE_CONSTRAINED = 3, /* Active HD Live under controller bitrate constraint -> hk_constrained_bps */
    NEST_HK_MODE_LIVE        = 4  /* Active unconstrained HD Live View -> hk_live_bps */
} nest_hk_mode_t;

typedef struct {
    bool     enabled;          /* Normal ABR enabled */
    bool     hk_enabled;       /* Opt-in --homekit-abr standalone loopback policy */
    uint32_t min_bitrate;      /* External ABR minimum (bps) */
    uint32_t max_bitrate;      /* Encoder maximum (bps) */
    uint32_t start_bitrate;    /* Clean session starting bitrate (bps) */
    uint32_t cur_bitrate;      /* Last configured hardware encoder bitrate (bps) */

    uint32_t hk_preview_bps;     /* Standalone loopback preview/low-res target (bps) */
    uint32_t hk_constrained_bps; /* Standalone loopback constrained-HD Live target (bps) */
    uint32_t hk_live_bps;        /* Standalone loopback 1080p live target (bps) */
    uint32_t hk_talk_bps;        /* Standalone loopback active-Talk target (bps) */

    uint32_t last_tick_ms;
    uint32_t last_drop_ms;
    uint32_t hold_until_ms;
    uint32_t last_hk_change_ms;
    uint32_t last_talk_ms;
    uint32_t idle_since_ms;
    int      high_ticks;
    int      mild_ticks;
    int      clean_ticks;
    bool     hk_active;        /* True while standalone HomeKit cap is governing encoder */
} nest_abr_t;

typedef struct {
    int      ext_playing;      /* Active non-loopback playing clients */
    int      loop_playing;     /* Active 127.0.0.1 playing clients */
    bool     ext_tcp_playing;  /* Any non-loopback TCP video client playing */
    bool     loop_tcp_playing; /* Any loopback TCP video client playing */
    size_t   ext_max_queued;   /* Max kernel+userspace TX queue among external TCP clients */
    size_t   loop_max_queued;  /* Max kernel+userspace TX queue among loopback TCP clients */
    bool     ext_skipped;      /* Any frame skip on external clients */
    bool     loop_skipped;     /* Any frame skip on loopback clients */
    bool           talk_active;      /* Active loopback track3 talkback session */
    uint32_t       hk_req_kbps;      /* Validated X-HomeKit-Bitrate hint (0 if none) */
    nest_hk_mode_t hk_mode;          /* Validated X-HomeKit-Mode state (NONE if absent) */
} nest_abr_obs_t;

typedef struct {
    bool        changed;
    uint32_t    next_bitrate;
    const char *reason;
    size_t      report_queued;
} nest_abr_decision_t;

/* Initialize ABR state with sane defaults and clamped HomeKit targets. */
void nest_abr_init(nest_abr_t *abr, bool enabled, uint32_t min_bps, uint32_t max_bps,
                   uint32_t start_bps, bool hk_enabled,
                   uint32_t hk_preview_kbps, uint32_t hk_live_kbps, uint32_t hk_talk_kbps);

/* Validate and parse an optional X-HomeKit-Bitrate header value (kbps). Returns 0 if invalid. */
uint32_t nest_abr_parse_hk_hint_kbps(const char *val);

/* Validate and parse an optional X-HomeKit-Mode header value. Returns NONE if absent/invalid. */
nest_hk_mode_t nest_abr_parse_hk_mode(const char *val);
const char *nest_abr_hk_mode_name(nest_hk_mode_t mode);

/* Pure state-machine step (called every >=500 ms). Does not touch IAV ioctls directly.
 * Caller applies IAV_IOC_SET_BITRATE_EX when decision.changed is true and commits
 * abr->cur_bitrate = decision.next_bitrate on ioctl success. */
nest_abr_decision_t nest_abr_step(nest_abr_t *abr, const nest_abr_obs_t *obs, uint32_t now);

#endif /* NEST_ABR_H */
