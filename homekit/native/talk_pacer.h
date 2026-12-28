#pragma once
// Deterministic low-latency 20 ms PCMU talkback pacer & RTP continuity classifier.
// Zero dynamic allocation, ARMv6-friendly, shared between camera.c and local simulator.
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TALK_PACER_FRAME_BYTES   160u  // 20 ms @ 8 kHz G.711 PCMU
#define TALK_PACER_RING_FRAMES   64u   // 1,280 ms maximum storage capacity (NOT target latency)
#define TALK_PACER_DEFAULT_PREFILL 3u  // 60 ms initial/post-underflow prefill (evaluated vs 40/60/80/100 ms)
#define TALK_PACER_CATCHUP_HI    8u    // 160 ms: begin gentle 2x catch-up (max 2 frames / 20 ms)
#define TALK_PACER_CATCHUP_LO    4u    // 80 ms: return to steady 1x pacing
#define TALK_PACER_STALE_MAX     20u   // 400 ms: hard stale-speech clamp ceiling
#define TALK_PACER_STALE_KEEP    8u    // 160 ms: keep freshest frames after stale clamp
#define TALK_PACER_SHORT_FLUSH_MS 60u  // flush short <prefill bursts after 60 ms
#define TALK_PACER_MAX_PLC_FRAMES 4u   // max consecutive PLC frames on small loss (80 ms)
#define TALK_BURST_MAX_AGE_MS    720u  // local queue age only, not end-to-end latency

typedef enum {
    TALK_RTP_START = 0,     // First packet of burst -> reset decoder cleanly
    TALK_RTP_CONTIGUOUS,    // Exact next packet within valid TS window -> NEVER reset
    TALK_RTP_LOSS,          // Small seq gap (2..10) -> run PLC, preserve decoder state
    TALK_RTP_LATE_OOO,      // Duplicate or out-of-order late packet -> drop safely
    TALK_RTP_RESET_SEQ,     // Severe seq jump (>10) -> reset decoder
    TALK_RTP_RESET_TS,      // Severe RTP timestamp jump (>500 ms) -> reset decoder
} talk_rtp_action_t;

typedef struct {
    talk_rtp_action_t action;
    uint32_t lost_pkts;
    uint32_t plc_frames;
    uint32_t tdiff;
    bool ts_unexpected;
} talk_rtp_decision_t;

typedef struct {
    uint8_t pcmu[TALK_PACER_FRAME_BYTES];
    uint64_t enq_ms;
    bool is_plc;
} talk_ring_slot_t;

typedef struct {
    talk_ring_slot_t slots[TALK_PACER_RING_FRAMES];
    uint32_t head;
    uint32_t tail;
    uint32_t count;

    uint32_t prefill_frames;
    uint32_t catchup_hi;
    uint32_t catchup_lo;
    uint32_t stale_max;
    uint32_t stale_keep;

    bool primed;
    bool catchup;
    bool burst_recovery; // Opt-in. Preserve the Step 2 policy by default.
    bool joined_tail;
    uint32_t joins;
    uint32_t thinned_plc;
    uint64_t prefill_start_ms;
    uint64_t last_rx_ms;
    uint64_t next_pace_ms;

    // Aggregate telemetry (zero raw audio)
    uint32_t occ_max;
    uint64_t occ_sum;
    uint32_t occ_samples;
    uint64_t lat_sum_ms;
    uint32_t lat_cnt;
    uint32_t lat_max_ms;
    uint32_t unf_count;
    uint32_t ovf_drops;
    uint32_t ovf_real;
    uint32_t ovf_plc;
    uint32_t stale_drops;
    uint32_t stale_real;
    uint32_t stale_plc;
    uint32_t tx_real;
    uint32_t tx_plc;
    uint32_t catchup_ticks;
    uint32_t tlat_max_ms;
    uint32_t tlat_gt40;
} talk_pacer_t;

typedef bool (*talk_pacer_emit_fn)(void *ctx, const uint8_t pcmu[TALK_PACER_FRAME_BYTES],
                                   uint64_t now_ms, bool is_plc);

// Classify inbound RTP continuity strictly by RTP seq/ts (never by wall-clock arrival jitter).
talk_rtp_decision_t talk_rtp_classify(bool have_prev, uint16_t prev_seq, uint32_t prev_ts,
                                      uint16_t rtp_seq, uint32_t rtp_ts,
                                      uint32_t sample_rate, uint8_t ptime_ms);

// Initialize or reset the pacer with explicit prefill target (frames of 20 ms; 0 = default 3 = 60 ms).
void talk_pacer_init(talk_pacer_t *p, uint32_t prefill_frames);
void talk_pacer_reset_stats(talk_pacer_t *p);
void talk_pacer_clear(talk_pacer_t *p);

// Enqueue one 20 ms (160 B) PCMU frame. Returns number of frames emitted immediately on prime (0..2).
unsigned talk_pacer_push(talk_pacer_t *p, const uint8_t pcmu[TALK_PACER_FRAME_BYTES],
                         uint64_t now_ms, bool is_plc, talk_pacer_emit_fn emit, void *ctx);

// Apply Step 2's depth clamp. Burst recovery checks elapsed age on each tick.
void talk_pacer_clamp_stale(talk_pacer_t *p);

// Advance steady 20 ms pacing tick. Returns number of frames emitted (0, 1, or 2).
unsigned talk_pacer_tick(talk_pacer_t *p, uint64_t now_ms, talk_pacer_emit_fn emit, void *ctx);

// Drain remaining fresh tail frames (<= stale_keep) cleanly on shutdown/idle.
unsigned talk_pacer_flush(talk_pacer_t *p, uint64_t now_ms, talk_pacer_emit_fn emit, void *ctx);
