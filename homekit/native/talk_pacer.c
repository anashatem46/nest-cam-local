#include "talk_pacer.h"
#include <string.h>

talk_rtp_decision_t talk_rtp_classify(bool have_prev, uint16_t prev_seq, uint32_t prev_ts,
                                      uint16_t rtp_seq, uint32_t rtp_ts,
                                      uint32_t sample_rate, uint8_t ptime_ms) {
    talk_rtp_decision_t d;
    memset(&d, 0, sizeof d);
    if (!have_prev) {
        d.action = TALK_RTP_START;
        return d;
    }

    uint16_t sdiff = (uint16_t)(rtp_seq - prev_seq);
    if (sdiff == 0 || sdiff > 32767u) {
        d.action = TALK_RTP_LATE_OOO;
        return d;
    }

    uint32_t tdiff = rtp_ts - prev_ts;
    d.tdiff = tdiff;
    uint32_t exp_ts = (sample_rate * (uint32_t)ptime_ms) / 1000u;
    if (exp_ts && tdiff != exp_ts * (uint32_t)sdiff)
        d.ts_unexpected = true;

    // 500 ms discontinuity window in negotiated clock (min 12000 ticks so even 48 kHz / 60 ms = 2880 is safe).
    uint32_t max_cont_ts = sample_rate / 2u;
    if (max_cont_ts < 12000u)
        max_cont_ts = 12000u;

    if (sdiff > 10u) {
        d.action = TALK_RTP_RESET_SEQ;
        d.lost_pkts = (uint32_t)(sdiff - 1u);
        return d;
    }
    if (tdiff > max_cont_ts) {
        d.action = TALK_RTP_RESET_TS;
        d.lost_pkts = (uint32_t)(sdiff - 1u);
        return d;
    }
    if (sdiff > 1u) {
        d.action = TALK_RTP_LOSS;
        d.lost_pkts = (uint32_t)(sdiff - 1u);
        d.plc_frames = d.lost_pkts > TALK_PACER_MAX_PLC_FRAMES ? TALK_PACER_MAX_PLC_FRAMES : d.lost_pkts;
        return d;
    }
    d.action = TALK_RTP_CONTIGUOUS;
    return d;
}

void talk_pacer_init(talk_pacer_t *p, uint32_t prefill_frames) {
    if (!p)
        return;
    memset(p, 0, sizeof *p);
    if (prefill_frames == 0)
        prefill_frames = TALK_PACER_DEFAULT_PREFILL;
    if (prefill_frames > 10u)
        prefill_frames = 10u;
    p->prefill_frames = prefill_frames;
    p->catchup_hi = TALK_PACER_CATCHUP_HI;
    p->catchup_lo = TALK_PACER_CATCHUP_LO;
    if (p->catchup_lo < p->prefill_frames)
        p->catchup_lo = p->prefill_frames;
    if (p->catchup_hi < p->catchup_lo + 4u)
        p->catchup_hi = p->catchup_lo + 4u;
    p->stale_max = TALK_PACER_STALE_MAX;
    p->stale_keep = TALK_PACER_STALE_KEEP;
    if (p->stale_keep < p->prefill_frames)
        p->stale_keep = p->prefill_frames;
    if (p->stale_max < p->catchup_hi + 4u)
        p->stale_max = p->catchup_hi + 4u;
}

void talk_pacer_reset_stats(talk_pacer_t *p) {
    if (!p)
        return;
    p->occ_max = 0;
    p->occ_sum = 0;
    p->occ_samples = 0;
    p->lat_sum_ms = 0;
    p->lat_cnt = 0;
    p->lat_max_ms = 0;
    p->unf_count = 0;
    p->ovf_drops = 0;
    p->ovf_real = 0;
    p->ovf_plc = 0;
    p->stale_drops = 0;
    p->stale_real = 0;
    p->stale_plc = 0;
    p->tx_real = 0;
    p->tx_plc = 0;
    p->joins = p->thinned_plc = 0;
    p->catchup_ticks = 0;
    p->tlat_max_ms = 0;
    p->tlat_gt40 = 0;
}

void talk_pacer_clear(talk_pacer_t *p) {
    if (!p)
        return;
    p->head = 0;
    p->tail = 0;
    p->count = 0;
    p->primed = false;
    p->catchup = false;
    p->joined_tail = false;
    p->prefill_start_ms = 0;
    p->next_pace_ms = 0;
}

static bool pop_and_emit(talk_pacer_t *p, uint64_t now_ms, talk_pacer_emit_fn emit, void *ctx) {
    if (!p || p->count == 0)
        return false;
    talk_ring_slot_t *s = &p->slots[p->tail];
    bool is_plc = s->is_plc;
    uint32_t lat = (now_ms >= s->enq_ms) ? (uint32_t)(now_ms - s->enq_ms) : 0u;
    p->lat_sum_ms += lat;
    p->lat_cnt++;
    if (lat > p->lat_max_ms)
        p->lat_max_ms = lat;
    p->tail = (p->tail + 1u) % TALK_PACER_RING_FRAMES;
    p->count--;
    bool ok = emit ? emit(ctx, s->pcmu, now_ms, is_plc) : true;
    if (ok) {
        if (is_plc) p->tx_plc++;
        else p->tx_real++;
    }
    return ok;
}

unsigned talk_pacer_push(talk_pacer_t *p, const uint8_t pcmu[TALK_PACER_FRAME_BYTES],
                         uint64_t now_ms, bool is_plc, talk_pacer_emit_fn emit, void *ctx) {
    if (!p || !pcmu)
        return 0;
    if (p->count == TALK_PACER_RING_FRAMES) {
        p->joined_tail = false;
        // Hard capacity overflow (1,280 ms): drop oldest frame deterministically.
        if (p->slots[p->tail].is_plc) p->ovf_plc++;
        else p->ovf_real++;
        p->tail = (p->tail + 1u) % TALK_PACER_RING_FRAMES;
        p->count--;
        p->ovf_drops++;
    }
    memcpy(p->slots[p->head].pcmu, pcmu, TALK_PACER_FRAME_BYTES);
    p->slots[p->head].enq_ms = now_ms;
    p->slots[p->head].is_plc = is_plc;
    p->head = (p->head + 1u) % TALK_PACER_RING_FRAMES;
    p->count++;
    p->last_rx_ms = now_ms;

    if (p->count > p->occ_max)
        p->occ_max = p->count;
    p->occ_sum += p->count;
    p->occ_samples++;

    if (!p->primed) {
        if (p->count == 1u)
            p->prefill_start_ms = now_ms;
        if (p->count >= p->prefill_frames) {
            p->primed = true;
            p->next_pace_ms = now_ms + 20u;
            // Emit first frame immediately on prime, retaining (prefill_frames - 1) as jitter cushion.
            return pop_and_emit(p, now_ms, emit, ctx) ? 1u : 0u;
        }
    }
    return 0;
}

void talk_pacer_clamp_stale(talk_pacer_t *p) {
    if (!p || p->burst_recovery || p->count <= p->stale_max)
        return;
    // Trim oldest stale frames down to stale_keep so recovery plays fresh live speech, not stale backlog.
    uint32_t drop = p->count - p->stale_keep;
    for (uint32_t i = 0; i < drop; ++i) {
        uint32_t idx = (p->tail + i) % TALK_PACER_RING_FRAMES;
        if (p->slots[idx].is_plc) p->stale_plc++;
        else p->stale_real++;
    }
    p->tail = (p->tail + drop) % TALK_PACER_RING_FRAMES;
    p->count -= drop;
    p->stale_drops += drop;
    p->catchup = (p->count > p->catchup_hi);
}

static int linear(uint8_t u) {
    unsigned v = (uint8_t)~u;
    int mag = (int)(((v & 15u) * 8u + 132u) << ((v >> 4) & 7u)) - 132;
    return v & 128u ? -mag : mag;
}

static uint8_t mulaw(int s) {
    unsigned mag = (unsigned)(s < 0 ? -s : s) + 132u;
    unsigned exp = 24u - (unsigned)__builtin_clz(mag);
    return (uint8_t)~((s < 0 ? 128u : 0u) | (exp << 4) | ((mag >> (exp + 3)) & 15u));
}

// Fit three contiguous real frames into two 20 ms slots. Choose two short
// waveform skips totalling 160 samples, minimizing mismatch at BOTH joins.
// Keep the onset, middle and end. Blend only the two 4 ms overlaps in PCM.
// No resampling, added playout packets, lookahead beyond the ring or heap.
static void join_three(talk_pacer_t *p) {
    talk_ring_slot_t *a = &p->slots[p->tail];
    talk_ring_slot_t *b = &p->slots[(p->tail + 1u) % TALK_PACER_RING_FRAMES];
    talk_ring_slot_t *c = &p->slots[(p->tail + 2u) % TALK_PACER_RING_FRAMES];
    if (a->is_plc || b->is_plc || c->is_plc)
        return;
    uint8_t src[480];
    memcpy(src, a->pcmu, 160);
    memcpy(src + 160, b->pcmu, 160);
    memcpy(src + 320, c->pcmu, 160);
    unsigned best = 80, score = UINT32_MAX;
    for (unsigned k = 48; k <= 112; k++) {
        unsigned err = 0;
        for (unsigned j = 64; j < 96; j += 2) {
            int x = linear(src[j]) - linear(src[j+k]);
            int y = linear(src[j+160+k]) - linear(src[j+320]);
            err += (unsigned)(x < 0 ? -x : x) + (unsigned)(y < 0 ? -y : y);
        }
        if (err < score) {
            best = k;
            score = err;
        }
    }
    for (unsigned i = 0; i < 2; ++i) {
        uint8_t *out = i ? c->pcmu : b->pcmu;
        const uint8_t *left = src + (i ? 160 + best : 0);
        const uint8_t *right = src + (i ? 320 : best);
        memcpy(out, left, 64);
        for (int j = 0; j < 32; j++)
            out[64+j] = mulaw(((31-j)*linear(left[64+j]) + (j+1)*linear(right[64+j])) / 32);
        memcpy(out + 96, right + 96, 64);
    }
    c->enq_ms = b->enq_ms;
    b->enq_ms = a->enq_ms;
    p->tail = (p->tail + 1u) % TALK_PACER_RING_FRAMES;
    p->count--;
    p->joins++;
    p->joined_tail = true;
}

static void trim_burst(talk_pacer_t *p, uint64_t now) {
    while (p->count) {
        talk_ring_slot_t *s = &p->slots[p->tail];
        if (now > s->enq_ms + TALK_BURST_MAX_AGE_MS) {
            p->stale_drops++;
            if (s->is_plc) p->stale_plc++;
            else p->stale_real++;
        } else if (p->count > p->catchup_hi && s->is_plc) {
            p->thinned_plc++;
        } else break;
        p->tail = (p->tail + 1u) % TALK_PACER_RING_FRAMES;
        p->count--;
        p->joined_tail = false;
    }
}

unsigned talk_pacer_tick(talk_pacer_t *p, uint64_t now_ms, talk_pacer_emit_fn emit, void *ctx) {
    if (!p)
        return 0;
    if (p->next_pace_ms && now_ms > p->next_pace_ms) {
        uint32_t tlat = (uint32_t)(now_ms - p->next_pace_ms);
        if (tlat > p->tlat_max_ms)
            p->tlat_max_ms = tlat;
        if (tlat > 40u)
            p->tlat_gt40++;
    }

    if (p->burst_recovery) {
        // A prefill timer can still be armed when push() primes the ring.
        if (p->next_pace_ms && now_ms < p->next_pace_ms)
            return 0;
        trim_burst(p, now_ms);
    } else talk_pacer_clamp_stale(p);

    unsigned sent = 0;
    if (!p->primed) {
        if (p->count > 0 && now_ms >= p->prefill_start_ms + TALK_PACER_SHORT_FLUSH_MS) {
            p->primed = true;
            if (pop_and_emit(p, now_ms, emit, ctx))
                sent++;
        }
    } else if (p->count == 0) {
        // Underflow only if Talk is still active (packets received within last 250 ms).
        if (p->last_rx_ms && now_ms < p->last_rx_ms + 250u)
            p->unf_count++;
        p->primed = false;
        p->catchup = false;
    } else {
        if (p->count > p->catchup_hi)
            p->catchup = true;
        else if (p->count <= p->catchup_lo)
            p->catchup = false;

        if (p->burst_recovery) {
            if (p->joined_tail) p->joined_tail = false;
            else if (p->catchup && p->count >= 3u) join_three(p);
        }
        unsigned want = (!p->burst_recovery && p->catchup && p->count >= 2u) ? 2u : 1u;
        if (want == 2u)
            p->catchup_ticks++;
        for (unsigned i = 0; i < want; ++i) {
            if (pop_and_emit(p, now_ms, emit, ctx))
                sent++;
        }
    }

    if (p->count > 0 || (p->last_rx_ms && now_ms < p->last_rx_ms + 300u)) {
        if (p->next_pace_ms == 0 || now_ms > p->next_pace_ms + (p->burst_recovery ? 10u : 100u))
            p->next_pace_ms = now_ms + 20u;
        else
            p->next_pace_ms += 20u;
    } else {
        p->next_pace_ms = 0;
        // A long burst can drain after the 300 ms timer grace period.
        // There will be no empty tick to unprime before the next burst.
        p->primed = p->catchup = p->joined_tail = false;
    }
    return sent;
}

unsigned talk_pacer_flush(talk_pacer_t *p, uint64_t now_ms, talk_pacer_emit_fn emit, void *ctx) {
    if (!p)
        return 0;
    if (p->burst_recovery) trim_burst(p, now_ms);
    else talk_pacer_clamp_stale(p);
    unsigned sent = 0;
    while (p->count > 0) {
        if (pop_and_emit(p, now_ms, emit, ctx))
            sent++;
    }
    talk_pacer_clear(p);
    return sent;
}
