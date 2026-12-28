// Stress simulation comparing A (Baseline), B (Fix 1 Fair Scheduling Only), and
// C (Fix 1 Scheduling + Fix 2 Standalone HomeKit Bitrate Management) under the
// exact observed 2,850 kbps + large 1 s IDR burst condition from Config A hardware logs.
// Uses exact production talk_pacer.c + nest_abr.c + stock libopus 1.5.2 HYBRID 0x68.
#include "talk_pacer.h"
#include "../../nest_rtsp/nest_abr.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SIM_TOTAL_MS      30000u   /* 30 s scenario: 5s preview, 10s live, 10s Talk, 5s recovery */
#define SIM_FRAME_MS      20u
#define SIM_VIDEO_MTU     1300u
#define RTSP_RX_BUF_CAP   65536u
#define RTSP_CHUNK_FIX1   4096u
#define RTSP_PKTS_FIX1    6u
#define RTSP_BUDGET_FIX1  8.0      /* 8 ms target */
#define ALSA_START_SAMP   640u     /* 80 ms @ 8 kHz */
#define ALSA_BUF_SAMP     6400u    /* 800 ms @ 8 kHz */
#define RTSP_TALK_Q_MAX   3200u    /* 400 ms @ 8 kHz */

typedef enum {
    MODE_A_BASELINE = 0,
    MODE_B_FIX1_ONLY,
    MODE_C_WHOLE_AU_STEP2,   /* Reproduces Step 2: Fix1+Fix2 with whole-AU relay_emit() IDR stall */
    MODE_D_INCREMENTAL_RELAY /* Incremental relay_emit_step() counting actual outgoing SRTP pkts */
} sim_mode_t;

typedef struct {
    double vals[20000];
    size_t n;
} dist_t;

static void dist_add(dist_t *d, double v) {
    if (d->n < 20000) d->vals[d->n++] = v;
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a, db = *(const double *)b;
    return (da > db) - (da < db);
}

static double dist_pct(dist_t *d, double pct) {
    if (d->n == 0) return 0.0;
    qsort(d->vals, d->n, sizeof(double), cmp_double);
    size_t idx = (size_t)((pct / 100.0) * (double)(d->n - 1));
    if (idx >= d->n) idx = d->n - 1;
    return d->vals[idx];
}

// Calibrated per-video-packet SRTP+sendto wall-clock duration (ms) on single-core ARMv6
// anchored to Camera 1 hardware measurements:
// - Config A (2,850 kbps, 85-89% CPU): 453 ms / 48 pkts = 9.4 ms/pkt
// - Step 2 (700-900 kbps + Talk, 65% CPU): 128 ms / ~22 SRTP pkts = ~5.8 ms/pkt under IDR burst
//   (includes AES-128-CTR+HMAC-SHA1 + UDP sendto + wlan0 TX softirq preemption at -83 dBm)
static double video_pkt_cost_ms(uint32_t cur_bps, bool talk_active, bool is_idr_burst) {
    double mbps = (double)cur_bps / 1000000.0;
    double base_cpu = 14.0 + 24.2 * mbps + (talk_active ? 22.0 : 0.0);
    if (base_cpu > 96.0) base_cpu = 96.0;
    double raw_ms = is_idr_burst ? 1.65 : 1.15;
    double free_frac = (100.0 - base_cpu) / 100.0;
    if (free_frac < 0.12) free_frac = 0.12;
    return raw_ms / free_frac;
}

static double modeled_cpu_pct(uint32_t cur_bps, bool talk_active) {
    double mbps = (double)cur_bps / 1000000.0;
    double cpu = 14.0 + 24.2 * mbps + (talk_active ? 22.0 : 0.0);
    return cpu > 99.0 ? 99.0 : cpu;
}

typedef struct {
    char label[48];
    double avg_v_kbps;
    uint32_t req_vbr_live;
    uint32_t cfg_live_kbps;
    uint32_t cfg_talk_kbps;
    double cb_p50;
    double cb_p95;
    double cb_p99;
    double cb_max;
    uint32_t cb_over8;
    uint32_t cb_gt15;
    uint32_t cb_gt40;
    uint32_t tlat_max;
    uint32_t tlat_gt40;
    uint32_t stale_drops;
    uint32_t ring_unf;
    uint32_t ring_ovf;
    uint32_t bogus_resets;
    uint32_t video_drops;
    uint32_t rx_buf_max;
    uint32_t tcp_q_max;
    uint32_t ring_lat_avg;
    uint32_t ring_lat_peak;
    double modeled_cpu_live;
    double modeled_cpu_talk;
} sched_result_t;

static bool dummy_emit(void *ctx, const uint8_t pcmu[TALK_PACER_FRAME_BYTES],
                       uint64_t now_ms, bool is_plc) {
    (void)ctx; (void)pcmu; (void)now_ms; (void)is_plc;
    return true;
}

typedef struct {
    uint16_t au_pkts; /* total SRTP packets in this AU (only non-zero on M=1 packet) */
    bool is_idr;
} sim_rtp_pkt_t;

#define SIM_Q_CAP 512u
typedef struct {
    sim_rtp_pkt_t items[SIM_Q_CAP];
    uint32_t head, tail, count;
} pkt_fifo_t;

static void fifo_push(pkt_fifo_t *q, sim_rtp_pkt_t p, uint32_t *drops) {
    if (q->count >= 200u) {
        if (drops) (*drops)++;
        return;
    }
    q->items[q->tail] = p;
    q->tail = (q->tail + 1u) % SIM_Q_CAP;
    q->count++;
}

static sim_rtp_pkt_t fifo_pop(pkt_fifo_t *q) {
    sim_rtp_pkt_t p = q->items[q->head];
    q->head = (q->head + 1u) % SIM_Q_CAP;
    q->count--;
    return p;
}

static sched_result_t run_stress(sim_mode_t mode, uint32_t live_kbps, uint32_t talk_kbps) {
    sched_result_t res;
    memset(&res, 0, sizeof res);
    if (mode == MODE_A_BASELINE)
        snprintf(res.label, sizeof res.label, "A: Baseline (pre-Fix1, 2850k)");
    else if (mode == MODE_B_FIX1_ONLY)
        snprintf(res.label, sizeof res.label, "B: Fix 1 Only (2850k, whole-AU)");
    else if (mode == MODE_C_WHOLE_AU_STEP2)
        snprintf(res.label, sizeof res.label, "Whole-AU Step2 (L=%uk T=%uk)", live_kbps, talk_kbps);
    else
        snprintf(res.label, sizeof res.label, "Incremental    (L=%uk T=%uk)", live_kbps, talk_kbps);

    bool use_hk_abr = (mode == MODE_C_WHOLE_AU_STEP2 || mode == MODE_D_INCREMENTAL_RELAY);
    nest_abr_t abr;
    nest_abr_init(&abr, true, 600000, 3000000, 1500000,
                  use_hk_abr, 400, live_kbps, talk_kbps);
    abr.cur_bitrate = 2850000; /* Start from exact observed Config A leftover ABR! */

    talk_pacer_t pacer;
    talk_pacer_init(&pacer, TALK_PACER_DEFAULT_PREFILL);
    bool have_prev_rtp = false;
    uint16_t prev_seq = 0;
    uint32_t prev_ts = 0;

    dist_t cb_dist;
    cb_dist.n = 0;

    double t_ms = 0.0;
    double next_video_ms = 0.0;
    double next_talk_rx_ms = 15000.0; /* Talk active 15.0s .. 25.0s (500 packets = 10s) */
    double next_pace_ms = 15020.0;
    double next_abr_ms = 0.0;
    double drain_timer_ms = -1.0;

    uint32_t video_frame_idx = 0;
    pkt_fifo_t tcp_q, rx_buf;
    memset(&tcp_q, 0, sizeof tcp_q);
    memset(&rx_buf, 0, sizeof rx_buf);
    uint32_t pending_srtp_pkts = 0;
    bool pending_is_idr = false;
    uint64_t total_video_bytes = 0;

    uint16_t talk_seq = 100;
    uint32_t talk_ts = 48000;
    uint32_t talk_udp_pending = 0;

    double cpu_live_sum = 0.0, cpu_talk_sum = 0.0;
    uint32_t cpu_live_n = 0, cpu_talk_n = 0;

    while (t_ms < (double)SIM_TOTAL_MS) {
        bool in_preview = (t_ms < 5000.0);
        bool in_talk = (t_ms >= 15000.0 && t_ms < 25000.0);
        uint32_t hk_vbr = in_preview ? 132u : 299u;

        // 1. Produce 30 fps H.264 AUs (1 Hz IDR = ~6.5x average frame size + SPS + PPS,
        // matching Step 2 observed ~20-26 SRTP pkts per 1080p IDR at 700-900 kbps).
        while (next_video_ms <= t_ms) {
            bool is_idr = (video_frame_idx % 30u) == 0u;
            double avg_frame_bytes = ((double)abr.cur_bitrate / 8.0) / 30.0;
            double frame_bytes = is_idr ? (avg_frame_bytes * 6.5) : (avg_frame_bytes * 0.81);
            uint32_t payload_pkts = (uint32_t)ceil(frame_bytes / (double)SIM_VIDEO_MTU);
            if (payload_pkts < 1) payload_pkts = 1;
            uint32_t total_au_pkts = payload_pkts + (is_idr ? 2u : 0u); /* SPS + PPS on IDR */
            for (uint32_t k = 0; k < total_au_pkts; ++k) {
                sim_rtp_pkt_t sp = {
                    .au_pkts = (k + 1u == total_au_pkts) ? (uint16_t)total_au_pkts : 0u,
                    .is_idr = is_idr
                };
                fifo_push(&tcp_q, sp, &res.video_drops);
            }
            if (tcp_q.count * SIM_VIDEO_MTU > res.tcp_q_max)
                res.tcp_q_max = tcp_q.count * SIM_VIDEO_MTU;
            video_frame_idx++;
            next_video_ms += 33.333;
        }

        // 2. Produce inbound HomeKit 20 ms talkback UDP packets (15s .. 25s)
        while (next_talk_rx_ms <= t_ms && next_talk_rx_ms < 25000.0) {
            if (talk_udp_pending < 128) talk_udp_pending++;
            next_talk_rx_ms += 20.0;
        }

        // 3. Step nest_abr every 500 ms
        while (next_abr_ms <= t_ms) {
            nest_abr_obs_t obs;
            memset(&obs, 0, sizeof obs);
            obs.loop_playing = 1;
            obs.loop_tcp_playing = true;
            obs.loop_max_queued = 4096u;
            obs.talk_active = in_talk;
            obs.hk_req_kbps = hk_vbr;
            nest_abr_decision_t d = nest_abr_step(&abr, &obs, (uint32_t)(next_abr_ms + 1000.0));
            if (d.changed) abr.cur_bitrate = d.next_bitrate;
            if (next_abr_ms >= 7000.0 && next_abr_ms < 15000.0) {
                cpu_live_sum += modeled_cpu_pct(abr.cur_bitrate, false);
                cpu_live_n++;
                res.cfg_live_kbps = abr.cur_bitrate / 1000u;
            } else if (next_abr_ms >= 16000.0 && next_abr_ms < 25000.0) {
                cpu_talk_sum += modeled_cpu_pct(abr.cur_bitrate, true);
                cpu_talk_n++;
                res.cfg_talk_kbps = abr.cur_bitrate / 1000u;
            }
            next_abr_ms += 500.0;
        }

        // 4. ADK RunLoop order: ProcessExpiredTimers() BEFORE ProcessSelectedFileHandles()
        if (t_ms >= 15000.0 && next_pace_ms <= t_ms) {
            uint64_t now_u = (uint64_t)t_ms;
            (void)talk_pacer_tick(&pacer, now_u, dummy_emit, NULL);
            if (pacer.next_pace_ms && t_ms < 25600.0) next_pace_ms = (double)pacer.next_pace_ms;
            else if (t_ms < 25600.0) next_pace_ms = (double)now_u + 20.0;
            else next_pace_ms = 1e9;
        }

        // 5. Service inbound Talk UDP packets
        if (talk_udp_pending > 0) {
            uint32_t burst = talk_udp_pending;
            for (uint32_t i = 0; i < burst; ++i) {
                uint16_t seq = talk_seq++;
                uint32_t ts = talk_ts;
                talk_ts += 480u;
                talk_rtp_decision_t rd = talk_rtp_classify(have_prev_rtp, prev_seq, prev_ts,
                                                           seq, ts, 24000u, 20u);
                if (rd.action == TALK_RTP_RESET_SEQ || rd.action == TALK_RTP_RESET_TS)
                    res.bogus_resets++;
                have_prev_rtp = true;
                prev_seq = seq;
                prev_ts = ts;
                uint8_t dummy_pcmu[TALK_PACER_FRAME_BYTES];
                memset(dummy_pcmu, 0x7f, sizeof dummy_pcmu);
                (void)talk_pacer_push(&pacer, dummy_pcmu, (uint64_t)t_ms, false, dummy_emit, NULL);
                if (pacer.next_pace_ms && (double)pacer.next_pace_ms < next_pace_ms)
                    next_pace_ms = (double)pacer.next_pace_ms;
                t_ms += 1.8;
            }
            talk_pacer_clamp_stale(&pacer);
            talk_udp_pending = 0;
        }

        // 6. Service RTSP TCP video ingest
        bool drain_ready = (drain_timer_ms >= 0.0 && t_ms >= drain_timer_ms);
        bool tcp_ready = (tcp_q.count > 0 && drain_timer_ms < 0.0 && pending_srtp_pkts == 0);
        if (drain_ready || tcp_ready) {
            if (drain_ready) drain_timer_ms = -1.0;
            double cb_t0 = t_ms;

            if (mode == MODE_A_BASELINE) {
                uint32_t take = tcp_q.count > 48u ? 48u : tcp_q.count;
                for (uint32_t k = 0; k < take; ++k)
                    fifo_push(&rx_buf, fifo_pop(&tcp_q), NULL);
                if (rx_buf.count * SIM_VIDEO_MTU > res.rx_buf_max)
                    res.rx_buf_max = rx_buf.count * SIM_VIDEO_MTU;
                while (rx_buf.count > 0) {
                    sim_rtp_pkt_t sp = fifo_pop(&rx_buf);
                    if (sp.au_pkts > 0) {
                        double c = video_pkt_cost_ms(abr.cur_bitrate, in_talk, sp.is_idr);
                        total_video_bytes += (uint64_t)sp.au_pkts * SIM_VIDEO_MTU;
                        t_ms += (double)sp.au_pkts * c;
                    } else {
                        t_ms += 0.02;
                    }
                }
            } else if (mode == MODE_B_FIX1_ONLY || mode == MODE_C_WHOLE_AU_STEP2) {
                // Whole-AU relay_emit(): counts incoming RTP callbacks only, then on M=1
                // synchronously emits ALL au_pkts SRTP packets in one uninterruptible call!
                unsigned pkts_done = 0;
                unsigned recvs = 0;
                bool yielded = false;
                while (rx_buf.count > 0) {
                    if (pkts_done >= RTSP_PKTS_FIX1 ||
                        (pkts_done > 0 && (t_ms - cb_t0) >= RTSP_BUDGET_FIX1)) {
                        yielded = true;
                        break;
                    }
                    sim_rtp_pkt_t sp = fifo_pop(&rx_buf);
                    pkts_done++;
                    if (sp.au_pkts > 0) {
                        double c = video_pkt_cost_ms(abr.cur_bitrate, in_talk, sp.is_idr);
                        total_video_bytes += (uint64_t)sp.au_pkts * SIM_VIDEO_MTU;
                        t_ms += (double)sp.au_pkts * c;
                    } else {
                        t_ms += 0.02;
                    }
                }
                while (!drain_ready && !yielded && tcp_q.count > 0) {
                    if (pkts_done >= RTSP_PKTS_FIX1 ||
                        (pkts_done > 0 && (t_ms - cb_t0) >= RTSP_BUDGET_FIX1) ||
                        recvs >= 4) {
                        yielded = true;
                        break;
                    }
                    uint32_t chunk_pkts = RTSP_CHUNK_FIX1 / SIM_VIDEO_MTU;
                    if (chunk_pkts > tcp_q.count) chunk_pkts = tcp_q.count;
                    for (uint32_t k = 0; k < chunk_pkts; ++k)
                        fifo_push(&rx_buf, fifo_pop(&tcp_q), NULL);
                    recvs++;
                    if (rx_buf.count * SIM_VIDEO_MTU > res.rx_buf_max)
                        res.rx_buf_max = rx_buf.count * SIM_VIDEO_MTU;
                    while (rx_buf.count > 0) {
                        if (pkts_done >= RTSP_PKTS_FIX1 ||
                            (pkts_done > 0 && (t_ms - cb_t0) >= RTSP_BUDGET_FIX1)) {
                            yielded = true;
                            break;
                        }
                        sim_rtp_pkt_t sp = fifo_pop(&rx_buf);
                        pkts_done++;
                        if (sp.au_pkts > 0) {
                            double c = video_pkt_cost_ms(abr.cur_bitrate, in_talk, sp.is_idr);
                            total_video_bytes += (uint64_t)sp.au_pkts * SIM_VIDEO_MTU;
                            t_ms += (double)sp.au_pkts * c;
                        } else {
                            t_ms += 0.02;
                        }
                    }
                }
                if (rx_buf.count > 0) drain_timer_ms = t_ms + 1.0;
            } else {
                // MODE_D_INCREMENTAL_RELAY: budgets ACTUAL outgoing SRTP packets + 8 ms wall clock!
                unsigned pkts_done = 0;
                unsigned rx_ingested = 0;
                unsigned recvs = 0;
                bool yielded = false;

                // Step 0: Drain pending outgoing SRTP fragments from current AU first
                while (pending_srtp_pkts > 0) {
                    if (pkts_done >= RTSP_PKTS_FIX1 ||
                        (pkts_done > 0 && (t_ms - cb_t0) >= RTSP_BUDGET_FIX1)) {
                        yielded = true;
                        break;
                    }
                    double c = video_pkt_cost_ms(abr.cur_bitrate, in_talk, pending_is_idr);
                    pending_srtp_pkts--;
                    pkts_done++;
                    total_video_bytes += SIM_VIDEO_MTU;
                    t_ms += c;
                }

                // Step 1: Process buffered rx_buf frames
                while (!yielded && rx_buf.count > 0) {
                    if (pkts_done >= RTSP_PKTS_FIX1 || rx_ingested >= 24u ||
                        ((pkts_done > 0 || rx_ingested > 0) && (t_ms - cb_t0) >= RTSP_BUDGET_FIX1)) {
                        yielded = true;
                        break;
                    }
                    sim_rtp_pkt_t sp = fifo_pop(&rx_buf);
                    rx_ingested++;
                    t_ms += 0.02;
                    if (sp.au_pkts > 0) {
                        pending_srtp_pkts = sp.au_pkts;
                        pending_is_idr = sp.is_idr;
                        while (pending_srtp_pkts > 0) {
                            if (pkts_done >= RTSP_PKTS_FIX1 ||
                                (pkts_done > 0 && (t_ms - cb_t0) >= RTSP_BUDGET_FIX1)) {
                                yielded = true;
                                break;
                            }
                            double c = video_pkt_cost_ms(abr.cur_bitrate, in_talk, pending_is_idr);
                            pending_srtp_pkts--;
                            pkts_done++;
                            total_video_bytes += SIM_VIDEO_MTU;
                            t_ms += c;
                        }
                    }
                }

                // Step 2: Bounded 4 KB recv chunks when no AU is pending
                while (!drain_ready && !yielded && pending_srtp_pkts == 0 && tcp_q.count > 0) {
                    if (pkts_done >= RTSP_PKTS_FIX1 ||
                        (pkts_done > 0 && (t_ms - cb_t0) >= RTSP_BUDGET_FIX1) ||
                        recvs >= 4) {
                        yielded = true;
                        break;
                    }
                    uint32_t chunk_pkts = RTSP_CHUNK_FIX1 / SIM_VIDEO_MTU;
                    if (chunk_pkts > tcp_q.count) chunk_pkts = tcp_q.count;
                    for (uint32_t k = 0; k < chunk_pkts; ++k)
                        fifo_push(&rx_buf, fifo_pop(&tcp_q), NULL);
                    recvs++;
                    if (rx_buf.count * SIM_VIDEO_MTU > res.rx_buf_max)
                        res.rx_buf_max = rx_buf.count * SIM_VIDEO_MTU;
                    while (!yielded && rx_buf.count > 0) {
                        if (pkts_done >= RTSP_PKTS_FIX1 || rx_ingested >= 24u ||
                            ((pkts_done > 0 || rx_ingested > 0) && (t_ms - cb_t0) >= RTSP_BUDGET_FIX1)) {
                            yielded = true;
                            break;
                        }
                        sim_rtp_pkt_t sp = fifo_pop(&rx_buf);
                        rx_ingested++;
                        t_ms += 0.02;
                        if (sp.au_pkts > 0) {
                            pending_srtp_pkts = sp.au_pkts;
                            pending_is_idr = sp.is_idr;
                            while (pending_srtp_pkts > 0) {
                                if (pkts_done >= RTSP_PKTS_FIX1 ||
                                    (pkts_done > 0 && (t_ms - cb_t0) >= RTSP_BUDGET_FIX1)) {
                                    yielded = true;
                                    break;
                                }
                                double c = video_pkt_cost_ms(abr.cur_bitrate, in_talk, pending_is_idr);
                                pending_srtp_pkts--;
                                pkts_done++;
                                total_video_bytes += SIM_VIDEO_MTU;
                                t_ms += c;
                            }
                        }
                    }
                }
                if (pending_srtp_pkts > 0 || rx_buf.count > 0)
                    drain_timer_ms = t_ms + 1.0;
            }

            double cb_dt = t_ms - cb_t0;
            dist_add(&cb_dist, cb_dt);
            if (cb_dt > res.cb_max) res.cb_max = cb_dt;
            if (cb_dt > 8.0) res.cb_over8++;
            if (cb_dt > 15.0) res.cb_gt15++;
            if (cb_dt > 40.0) res.cb_gt40++;
            continue;
        }

        double next_ev = next_video_ms;
        if (next_talk_rx_ms < 25000.0 && next_talk_rx_ms < next_ev) next_ev = next_talk_rx_ms;
        if (t_ms >= 15000.0 && next_pace_ms < next_ev) next_ev = next_pace_ms;
        if (next_abr_ms < next_ev) next_ev = next_abr_ms;
        if (drain_timer_ms >= 0.0 && drain_timer_ms < next_ev) next_ev = drain_timer_ms;
        if (next_ev <= t_ms) next_ev = t_ms + 0.5;
        t_ms = next_ev;
    }

    res.req_vbr_live = 299;
    res.avg_v_kbps = ((double)total_video_bytes * 8.0) / ((double)SIM_TOTAL_MS);
    res.cb_p50 = dist_pct(&cb_dist, 50.0);
    res.cb_p95 = dist_pct(&cb_dist, 95.0);
    res.cb_p99 = dist_pct(&cb_dist, 99.0);
    res.tlat_max = pacer.tlat_max_ms;
    res.tlat_gt40 = pacer.tlat_gt40;
    res.stale_drops = pacer.stale_drops;
    res.ring_unf = pacer.unf_count;
    res.ring_ovf = pacer.ovf_drops;
    res.ring_lat_avg = pacer.lat_cnt ? (uint32_t)(pacer.lat_sum_ms / pacer.lat_cnt) : 0;
    res.ring_lat_peak = pacer.lat_max_ms;
    res.modeled_cpu_live = cpu_live_n ? (cpu_live_sum / cpu_live_n) : 0.0;
    res.modeled_cpu_talk = cpu_talk_n ? (cpu_talk_sum / cpu_talk_n) : 0.0;
    return res;
}

static void print_res(const sched_result_t *r) {
    printf("%-32s | v=%5.0fk | L/T=%4u/%3u | cb(50/95/99/max)=%4.1f/%5.1f/%5.1f/%5.1fms (o8=%-3u g15=%-3u g40=%-2u) | tlat=%3ums/%-2u | stale=%-2u unf=%-2u ovf=%-2u rst=%u | vdrop=%-3u rxmax=%5uB | lat=%2u/%3ums | modCPU(L/T)=%4.1f/%4.1f%%\n",
           r->label, r->avg_v_kbps, r->cfg_live_kbps, r->cfg_talk_kbps,
           r->cb_p50, r->cb_p95, r->cb_p99, r->cb_max,
           r->cb_over8, r->cb_gt15, r->cb_gt40,
           r->tlat_max, r->tlat_gt40,
           r->stale_drops, r->ring_unf, r->ring_ovf, r->bogus_resets,
           r->video_drops, r->rx_buf_max,
           r->ring_lat_avg, r->ring_lat_peak,
           r->modeled_cpu_live, r->modeled_cpu_talk);
}

int main(void) {
    printf("=== PART 1: REPRODUCING WHOLE-AU relay_emit() IDR BURST VS INCREMENTAL relay_emit_step() ===\n");
    printf("Scenario: 30s (5s Preview 400k -> 10s Live 900k -> 10s Talk 700k -> 5s Recovery; 1 Hz 1080p IDR bursts)\n");
    printf("Note: modCPU(L/T) is modeled from Camera 1 hardware curves, NOT a physical hardware measurement.\n\n");

    sched_result_t a = run_stress(MODE_A_BASELINE, 900, 700);
    sched_result_t b = run_stress(MODE_B_FIX1_ONLY, 900, 700);
    sched_result_t c = run_stress(MODE_C_WHOLE_AU_STEP2, 900, 700);
    sched_result_t d = run_stress(MODE_D_INCREMENTAL_RELAY, 900, 700);
    print_res(&a);
    print_res(&b);
    print_res(&c);
    print_res(&d);

    /* Assert reproduction of whole-AU IDR stall (>40 ms) AND complete elimination by incremental relay_emit_step */
    if (c.cb_max <= 40.0 || c.cb_gt40 == 0) {
        fprintf(stderr, "FAIL: Expected Whole-AU Step 2 model to reproduce >40ms IDR stall (got max=%.1f g40=%u)\n",
                c.cb_max, c.cb_gt40);
        return 1;
    }
    if (d.stale_drops != 0 || d.bogus_resets != 0 || d.video_drops != 0 ||
        d.cb_max > 15.0 || d.cb_gt40 != 0 || d.tlat_gt40 != 0 ||
        d.cfg_live_kbps != 900 || d.cfg_talk_kbps != 700) {
        fprintf(stderr, "FAIL: Incremental 900/700 target missed (stale=%u rst=%u vdrop=%u cb_max=%.1f g40=%u tlat_gt40=%u)\n",
                d.stale_drops, d.bogus_resets, d.video_drops, d.cb_max, d.cb_gt40, d.tlat_gt40);
        return 1;
    }

    printf("\n=== PART 2: HIGH-QUALITY LIVE VIEW BITRATE EVALUATION MATRIX (Preview=400k, Talk=700k, Live=900..2000k) ===\n");
    const uint32_t live_matrix[] = {900, 1200, 1500, 1800, 2000};
    for (size_t i = 0; i < sizeof live_matrix / sizeof live_matrix[0]; ++i) {
        uint32_t lk = live_matrix[i];
        sched_result_t whole = run_stress(MODE_C_WHOLE_AU_STEP2, lk, 700);
        sched_result_t incr  = run_stress(MODE_D_INCREMENTAL_RELAY, lk, 700);
        print_res(&whole);
        print_res(&incr);
        if (incr.stale_drops != 0 || incr.bogus_resets != 0 || incr.video_drops != 0 ||
            incr.cb_gt40 != 0 || incr.tlat_gt40 != 0 ||
            incr.cfg_live_kbps != lk || incr.cfg_talk_kbps != 700) {
            fprintf(stderr, "FAIL: Incremental matrix target missed at Live=%uk (cb_max=%.1f g40=%u tlat_gt40=%u vdrop=%u)\n",
                    lk, incr.cb_max, incr.cb_gt40, incr.tlat_gt40, incr.video_drops);
            return 1;
        }
    }

    printf("\nALL IDR BURST REPRODUCTION, INCREMENTAL RELAY, AND LIVE BITRATE MATRIX CHECKS PASSED\n");
    return 0;
}
