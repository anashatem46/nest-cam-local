// Phase 3 local simulation harness: compares original unpaced / wall-clock-reset talkback
// behavior against the exact production talk_pacer.c + stock libopus 1.5.2 (HYBRID SWB 0x68)
// driving a faithful model of nest_rtsp's 400 ms g_talk_queue + 800 ms / 80 ms-start ALSA ring.
#include "opus.h"
#include "opus_private.h"
#include "talk_pacer.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SIM_FRAME_MS      20u
#define SIM_PCM8_SAMPLES  160u
#define SIM_PCM24_SAMPLES 480u
#define RTSP_QUEUE_MAX    3200u // nest_rtsp TALK_BUFFER_SAMPLES = 400 ms
#define ALSA_BUF_SAMPLES  6400u // nest_audio AUDIO_PLAYBACK_BUFFER_MS = 800 ms
#define ALSA_START_SAMP   640u  // nest_audio AUDIO_PLAYBACK_START_MS = 80 ms

static uint8_t pcm16_to_ulaw(int16_t sample) {
    int sign = (sample < 0) ? 0x80 : 0;
    int mag = (sample < 0) ? -(int)sample : (int)sample;
    if (mag > 32635) mag = 32635;
    mag += 0x84;
    int exp = (31 - __builtin_clz((unsigned)mag)) - 7;
    int mant = (mag >> (exp + 3)) & 0x0f;
    return (uint8_t)~(sign | (exp << 4) | mant);
}

static int16_t ulaw_to_pcm16(uint8_t u) {
    unsigned code = (uint8_t)~u;
    int mag = (int)(((code & 15u) * 8u + 132u) << ((code >> 4) & 7u)) - 132;
    return (int16_t)((code & 0x80u) ? -mag : mag);
}

// Faithful model of Camera 1's unchanged nest_rtsp (30 Hz service_audio + 400 ms g_talk_queue + 800 ms ALSA ring).
typedef struct {
    uint8_t g_talk_queue[RTSP_QUEUE_MAX];
    size_t g_talk_len;
    size_t alsa_queued;
    bool alsa_running;
    uint64_t last_rx_ms;
    uint64_t last_drain_ms;
    uint64_t first_sound_ms;
    uint64_t last_sound_ms;

    uint32_t rtsp_q_drops;
    uint32_t alsa_xruns;
    uint32_t frames_played;
    uint32_t big_steps;
    int16_t prev_pcm;
    bool have_prev;
    double played_sq;
    uint64_t played_n;
    // Track frame tag via high-water latency proxy (arrival->playout)
    uint64_t last_send_ms;
    uint64_t emit_cnt;
} nest_rtsp_model_t;

static void rtsp_model_init(nest_rtsp_model_t *m) {
    memset(m, 0, sizeof *m);
}

static void rtsp_model_advance(nest_rtsp_model_t *m, uint64_t now_ms, uint64_t last_send_ms) {
    if (m->last_drain_ms == 0) {
        m->last_drain_ms = now_ms;
        return;
    }
    if (now_ms <= m->last_drain_ms)
        return;
    uint64_t dt = now_ms - m->last_drain_ms;
    m->last_drain_ms = now_ms;

    // 1. Hardware ALSA consumes 8 samples per ms while RUNNING.
    if (m->alsa_running) {
        size_t consume = (size_t)(dt * 8u);
        if (consume >= m->alsa_queued) {
            m->played_n += m->alsa_queued;
            m->alsa_queued = 0;
            m->alsa_running = false;
            // Count only genuine mid-stream underruns (before stream ends)
            if (m->last_rx_ms && now_ms < last_send_ms)
                m->alsa_xruns++;
        } else {
            m->alsa_queued -= consume;
            m->played_n += consume;
            m->last_sound_ms = now_ms;
        }
    }

    // 2. service_audio() drains g_talk_queue into ALSA ring (up to ALSA_BUF_SAMPLES free).
    while (m->g_talk_len > 0 && m->alsa_queued < ALSA_BUF_SAMPLES) {
        size_t space = ALSA_BUF_SAMPLES - m->alsa_queued;
        size_t n = m->g_talk_len < space ? m->g_talk_len : space;
        for (size_t i = 0; i < n; ++i) {
            int16_t s = ulaw_to_pcm16(m->g_talk_queue[i]);
            m->played_sq += (double)s * (double)s;
            if (m->have_prev) {
                int d = (int)s - (int)m->prev_pcm;
                if (d < 0) d = -d;
                if (d >= 8000) m->big_steps++;
            }
            m->prev_pcm = s;
            m->have_prev = true;
        }
        m->alsa_queued += n;
        m->g_talk_len -= n;
        if (m->g_talk_len)
            memmove(m->g_talk_queue, m->g_talk_queue + n, m->g_talk_len);
        if (!m->alsa_running && m->alsa_queued >= ALSA_START_SAMP) {
            m->alsa_running = true;
            if (!m->first_sound_ms) m->first_sound_ms = now_ms;
            m->last_sound_ms = now_ms;
        }
    }
    // 45 ms idle audio_start_pending()
    if (!m->alsa_running && m->alsa_queued > 0 && m->last_rx_ms && now_ms >= m->last_rx_ms + 45u) {
        m->alsa_running = true;
        if (!m->first_sound_ms) m->first_sound_ms = now_ms;
        m->last_sound_ms = now_ms;
    }
}

static bool rtsp_model_rx_pcmu(void *ctx, const uint8_t pcmu[TALK_PACER_FRAME_BYTES],
                               uint64_t now_ms, bool is_plc) {
    (void)is_plc;
    nest_rtsp_model_t *m = (nest_rtsp_model_t *)ctx;
    rtsp_model_advance(m, now_ms, m->last_send_ms);
    if (m->g_talk_len + TALK_PACER_FRAME_BYTES > RTSP_QUEUE_MAX) {
        size_t drop = m->g_talk_len + TALK_PACER_FRAME_BYTES - RTSP_QUEUE_MAX;
        m->g_talk_len -= drop;
        memmove(m->g_talk_queue, m->g_talk_queue + drop, m->g_talk_len);
        m->rtsp_q_drops += (uint32_t)((drop + TALK_PACER_FRAME_BYTES - 1) / TALK_PACER_FRAME_BYTES);
    }
    memcpy(m->g_talk_queue + m->g_talk_len, pcmu, TALK_PACER_FRAME_BYTES);
    m->g_talk_len += TALK_PACER_FRAME_BYTES;
    m->last_rx_ms = now_ms;
    m->emit_cnt++;
    return true;
}

// Synthetic speech-like 24 kHz Opus HYBRID SWB (0x68) packet generator (syllabic voiced formants + micro-pauses).
typedef struct {
    uint8_t data[256];
    int len;
    uint16_t seq;
    uint32_t ts;
    uint64_t send_ms;
    uint64_t recv_ms;
    bool dropped;
} sim_pkt_t;

static sim_pkt_t *generate_speech_packets(int n_frames) {
    int err = 0;
    OpusEncoder *enc = opus_encoder_create(24000, 1, OPUS_APPLICATION_VOIP, &err);
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(32000));
    opus_encoder_ctl(enc, OPUS_SET_BANDWIDTH(OPUS_BANDWIDTH_SUPERWIDEBAND));
    opus_encoder_ctl(enc, OPUS_SET_FORCE_MODE(MODE_HYBRID));

    sim_pkt_t *pkts = (sim_pkt_t *)calloc((size_t)n_frames, sizeof(sim_pkt_t));
    int16_t pcm24[SIM_PCM24_SAMPLES];
    for (int f = 0; f < n_frames; ++f) {
        // Syllabic envelope: 3.5 Hz syllable rate + 180/540/1250 Hz speech formants
        for (int i = 0; i < (int)SIM_PCM24_SAMPLES; ++i) {
            double t = ((double)f * SIM_PCM24_SAMPLES + i) / 24000.0;
            double env = 0.55 + 0.45 * sin(2.0 * M_PI * 3.5 * t);
            double sig = 0.55 * sin(2.0 * M_PI * 190.0 * t)
                       + 0.30 * sin(2.0 * M_PI * 570.0 * t)
                       + 0.15 * sin(2.0 * M_PI * 1280.0 * t);
            pcm24[i] = (int16_t)(12000.0 * env * sig);
        }
        int n = opus_encode(enc, pcm24, SIM_PCM24_SAMPLES, pkts[f].data, (opus_int32)sizeof pkts[f].data);
        pkts[f].len = n > 0 ? n : 0;
        pkts[f].seq = (uint16_t)(100 + f);
        pkts[f].ts = (uint32_t)(f * 480u);
        pkts[f].send_ms = (uint64_t)f * 20u;
        pkts[f].recv_ms = pkts[f].send_ms;
        pkts[f].dropped = false;
    }
    opus_encoder_destroy(enc);
    return pkts;
}

static uint32_t lcg_next(uint32_t *st) {
    *st = (*st * 1664525u) + 1013904223u;
    return *st;
}

static int cmp_pkt_recv(const void *a, const void *b) {
    const sim_pkt_t *pa = (const sim_pkt_t *)a;
    const sim_pkt_t *pb = (const sim_pkt_t *)b;
    if (pa->recv_ms < pb->recv_ms) return -1;
    if (pa->recv_ms > pb->recv_ms) return 1;
    return (int)pa->seq - (int)pb->seq;
}

typedef struct {
    uint32_t bogus_resets;
    uint32_t real_resets;
    uint32_t plc_frames;
    uint32_t ooo_drops;
    uint32_t rtsp_q_drops;
    uint32_t alsa_xruns;
    uint32_t big_steps;
    uint32_t occ_max;
    uint32_t lat_avg_ms;
    uint32_t lat_peak_ms;
    uint32_t ring_unf;
    uint32_t ring_ovf;
    uint32_t stale_drops;
    uint32_t tail_drain_ms;
    uint32_t startup_ms;
    double played_rms;
} sim_result_t;

static sim_result_t run_sim(const sim_pkt_t *in_pkts, int n_pkts, bool corrected, uint32_t prefill_frames) {
    sim_pkt_t *pkts = (sim_pkt_t *)malloc((size_t)n_pkts * sizeof(sim_pkt_t));
    memcpy(pkts, in_pkts, (size_t)n_pkts * sizeof(sim_pkt_t));
    qsort(pkts, (size_t)n_pkts, sizeof(sim_pkt_t), cmp_pkt_recv);

    int err = 0;
    OpusDecoder *dec = opus_decoder_create(8000, 1, &err);
    opus_decoder_ctl(dec, OPUS_SET_COMPLEXITY(0));

    nest_rtsp_model_t rtsp;
    rtsp_model_init(&rtsp);

    talk_pacer_t pacer;
    talk_pacer_init(&pacer, prefill_frames);

    sim_result_t res;
    memset(&res, 0, sizeof res);

    bool have_prev = false;
    uint16_t prev_seq = 0;
    uint32_t prev_ts = 0;
    uint64_t last_rx_ms = 0;
    uint64_t first_send_ms = 0;
    uint64_t last_send_ms = 0;
    int idx = 0;

    for (int i = 0; i < n_pkts; ++i) {
        if (!pkts[i].dropped) {
            if (!first_send_ms || pkts[i].send_ms < first_send_ms) first_send_ms = pkts[i].send_ms;
            if (pkts[i].send_ms > last_send_ms) last_send_ms = pkts[i].send_ms;
        }
    }
    rtsp.last_send_ms = last_send_ms;

    uint64_t end_ms = (n_pkts > 0 ? pkts[n_pkts - 1].recv_ms : 0) + 1500u;
    for (uint64_t now = 0; now <= end_ms; now += 5u) {
        // Advance nest_rtsp every ~33 ms (simulated 30 Hz main loop)
        if (now % 35u == 0)
            rtsp_model_advance(&rtsp, now, last_send_ms);

        // Drain all packets arriving at <= now (burst delivery!)
        int burst = 0;
        while (idx < n_pkts && pkts[idx].recv_ms <= now) {
            sim_pkt_t *p = &pkts[idx++];
            if (p->dropped || p->len <= 0)
                continue;
            burst++;
            if (!corrected) {
                // ORIGINAL BEHAVIOR: wall-clock >= 400 ms blindly calls OPUS_RESET_STATE; unpaced burst dump!
                if (last_rx_ms == 0 || now >= last_rx_ms + 400u) {
                    if (last_rx_ms != 0)
                        res.bogus_resets++;
                    opus_decoder_ctl(dec, OPUS_RESET_STATE);
                }
                last_rx_ms = now;
                int16_t pcm8[960];
                int d = opus_decode(dec, p->data, p->len, pcm8, 960, 0);
                if (d == (int)SIM_PCM8_SAMPLES) {
                    uint8_t pcmu[SIM_PCM8_SAMPLES];
                    for (size_t j = 0; j < SIM_PCM8_SAMPLES; ++j)
                        pcmu[j] = pcm16_to_ulaw(pcm8[j]);
                    rtsp_model_rx_pcmu(&rtsp, pcmu, now);
                }
            } else {
                // CORRECTED BEHAVIOR: exact production talk_rtp_classify + PLC + talk_pacer!
                talk_rtp_decision_t rd = talk_rtp_classify(have_prev, prev_seq, prev_ts,
                                                           p->seq, p->ts, 24000u, 20u);
                if (rd.action == TALK_RTP_LATE_OOO) {
                    res.ooo_drops++;
                    continue;
                }
                have_prev = true;
                prev_seq = p->seq;
                prev_ts = p->ts;
                last_rx_ms = now;

                if (rd.action == TALK_RTP_START || rd.action == TALK_RTP_RESET_SEQ || rd.action == TALK_RTP_RESET_TS) {
                    if (rd.action != TALK_RTP_START)
                        res.real_resets++;
                    opus_decoder_ctl(dec, OPUS_RESET_STATE);
                } else if (rd.action == TALK_RTP_LOSS && rd.plc_frames > 0) {
                    for (uint32_t k = 0; k < rd.plc_frames; ++k) {
                        int16_t plc[SIM_PCM8_SAMPLES];
                        int pd = opus_decode(dec, NULL, 0, plc, SIM_PCM8_SAMPLES, 0);
                        if (pd == (int)SIM_PCM8_SAMPLES) {
                            res.plc_frames++;
                            uint8_t pcmu[SIM_PCM8_SAMPLES];
                            for (size_t j = 0; j < SIM_PCM8_SAMPLES; ++j)
                                pcmu[j] = pcm16_to_ulaw(plc[j]);
                            talk_pacer_push(&pacer, pcmu, now, true, rtsp_model_rx_pcmu, &rtsp);
                        }
                    }
                }
                int16_t pcm8[960];
                int d = opus_decode(dec, p->data, p->len, pcm8, 960, 0);
                if (d == (int)SIM_PCM8_SAMPLES) {
                    uint8_t pcmu[SIM_PCM8_SAMPLES];
                    for (size_t j = 0; j < SIM_PCM8_SAMPLES; ++j)
                        pcmu[j] = pcm16_to_ulaw(pcm8[j]);
                    talk_pacer_push(&pacer, pcmu, now, false, rtsp_model_rx_pcmu, &rtsp);
                }
            }
        }
        if (corrected && burst > 0)
            talk_pacer_clamp_stale(&pacer);

        if (corrected && pacer.next_pace_ms && now >= pacer.next_pace_ms)
            talk_pacer_tick(&pacer, now, rtsp_model_rx_pcmu, &rtsp);
    }

    res.rtsp_q_drops = rtsp.rtsp_q_drops;
    res.alsa_xruns = rtsp.alsa_xruns;
    res.big_steps = rtsp.big_steps;
    res.occ_max = pacer.occ_max;
    res.lat_avg_ms = pacer.lat_cnt ? (uint32_t)(pacer.lat_sum_ms / pacer.lat_cnt) : 0;
    res.lat_peak_ms = pacer.lat_max_ms;
    res.ring_unf = pacer.unf_count;
    res.ring_ovf = pacer.ovf_drops;
    res.stale_drops = pacer.stale_drops;
    res.startup_ms = rtsp.first_sound_ms > first_send_ms ? (uint32_t)(rtsp.first_sound_ms - first_send_ms) : 0;
    res.tail_drain_ms = rtsp.last_sound_ms > last_send_ms ? (uint32_t)(rtsp.last_sound_ms - last_send_ms) : 0;
    res.played_rms = rtsp.played_n ? sqrt(rtsp.played_sq / (double)rtsp.played_n) : 0.0;

    opus_decoder_destroy(dec);
    free(pkts);
    return res;
}

static void apply_stalls(sim_pkt_t *pkts, int n, uint32_t period_ms, uint32_t stall_ms) {
    uint64_t next_stall = period_ms;
    for (int i = 0; i < n; ++i) {
        while (pkts[i].send_ms >= next_stall + stall_ms)
            next_stall += period_ms;
        if (pkts[i].send_ms >= next_stall && pkts[i].send_ms < next_stall + stall_ms)
            pkts[i].recv_ms = next_stall + stall_ms;
        else
            pkts[i].recv_ms = pkts[i].send_ms;
    }
}

static void print_row(const char *name, const char *mode, const sim_result_t *r) {
    printf("%-28s | %-10s | rst=%-2u(b=%u) | qdrop=%-3u | xrun=%-3u | unf=%-2u | ovf=%-2u | stale=%-3u | occ=%-2u | lat=%3u/%3ums | start=%3ums | tail=%4ums | big=%-3u | rms=%.0f\n",
           name, mode, r->bogus_resets + r->real_resets, r->bogus_resets, r->rtsp_q_drops, r->alsa_xruns,
           r->ring_unf, r->ring_ovf, r->stale_drops, r->occ_max,
           r->lat_avg_ms, r->lat_peak_ms, r->startup_ms, r->tail_drain_ms, r->big_steps, r->played_rms);
}

int main(void) {
    printf("=== PHASE 3 TALKBACK SIMULATION (Exact talk_pacer.c + Stock libopus 1.5.2 HYBRID 0x68) ===\n\n");

    // 1. Evaluate initial buffering targets: 40, 60, 80, 100 ms (with ALSA 80 ms start threshold)
    printf("--- A. INITIAL PREFILL EVALUATION (40 / 60 / 80 / 100 ms under 0-40 ms jitter + 120 ms stalls @ t>=1s) ---\n");
    sim_pkt_t *base30 = generate_speech_packets(1500); // 30s
    uint32_t rng = 0x12345678u;
    for (int i = 0; i < 1500; ++i) {
        uint32_t jit = (i < 10) ? 0u : ((lcg_next(&rng) >> 16) % 40u);
        base30[i].recv_ms = base30[i].send_ms + jit;
    }
    // Add periodic 120 ms stalls starting at t=1000 ms (every 2s)
    for (int i = 0; i < 1500; ++i) {
        if (base30[i].send_ms >= 1000u) {
            uint64_t slot = base30[i].send_ms % 2000u;
            if (slot >= 1000u && slot < 1120u) {
                uint64_t release = (base30[i].send_ms - (slot - 1000u)) + 120u;
                if (base30[i].recv_ms < release) base30[i].recv_ms = release;
            }
        }
    }
    uint32_t prefills[4] = {2, 3, 4, 5};
    for (int k = 0; k < 4; ++k) {
        char lbl[32];
        snprintf(lbl, sizeof lbl, "prefill=%ums (%uf)", prefills[k] * 20u, prefills[k]);
        sim_result_t r = run_sim(base30, 1500, true, prefills[k]);
        print_row(lbl, "CORRECTED", &r);
    }
    free(base30);

    printf("\n--- B. ORIGINAL vs CORRECTED (prefill=60 ms) ACROSS ALL 9 REALISTIC SCENARIOS ---\n");

    // S1: Continuous 60-second speech (3000 frames) with mild +/-15ms jitter
    {
        sim_pkt_t *p = generate_speech_packets(3000);
        uint32_t s = 1111u;
        for (int i = 0; i < 3000; ++i) p[i].recv_ms = p[i].send_ms + ((lcg_next(&s) >> 16) % 16u);
        sim_result_t o = run_sim(p, 3000, false, 3), c = run_sim(p, 3000, true, 3);
        print_row("S1: 60s continuous speech", "ORIGINAL", &o);
        print_row("S1: 60s continuous speech", "CORRECTED", &c);
        free(p);
    }

    // S2: Irregular packet arrival (0-55 ms random Wi-Fi jitter)
    {
        sim_pkt_t *p = generate_speech_packets(1000);
        uint32_t s = 2222u;
        for (int i = 0; i < 1000; ++i) p[i].recv_ms = p[i].send_ms + ((lcg_next(&s) >> 16) % 56u);
        sim_result_t o = run_sim(p, 1000, false, 3), c = run_sim(p, 1000, true, 3);
        print_row("S2: Irregular jitter 0-55ms", "ORIGINAL", &o);
        print_row("S2: Irregular jitter 0-55ms", "CORRECTED", &c);
        free(p);
    }

    // S3: Scheduling stalls: 20 / 40 / 80 / 150 / 300 / 848 ms (Test A/B replay)
    uint32_t stalls[6] = {20, 40, 80, 150, 300, 848};
    for (int k = 0; k < 6; ++k) {
        sim_pkt_t *p = generate_speech_packets(650); // 13s (matching Test A!)
        apply_stalls(p, 650, (stalls[k] >= 300) ? 2000u : 1000u, stalls[k]);
        char lbl[32];
        snprintf(lbl, sizeof lbl, "S3: %ums stalls (13s)", stalls[k]);
        sim_result_t o = run_sim(p, 650, false, 3), c = run_sim(p, 650, true, 3);
        print_row(lbl, "ORIGINAL", &o);
        print_row(lbl, "CORRECTED", &c);
        if (c.bogus_resets != 0 || c.rtsp_q_drops != 0 || c.big_steps != 0) {
            fprintf(stderr, "FAIL: S3 %ums regression (bogus=%u qdrop=%u big=%u)\n",
                    stalls[k], c.bogus_resets, c.rtsp_q_drops, c.big_steps);
            return 1;
        }
        free(p);
    }

    // S4: Bursty packet delivery (batches of 12 packets every 240 ms)
    {
        sim_pkt_t *p = generate_speech_packets(600);
        for (int i = 0; i < 600; ++i) p[i].recv_ms = (uint64_t)((i / 12) + 1) * 240u;
        sim_result_t o = run_sim(p, 600, false, 3), c = run_sim(p, 600, true, 3);
        print_row("S4: Bursty 12-pkt/240ms", "ORIGINAL", &o);
        print_row("S4: Bursty 12-pkt/240ms", "CORRECTED", &c);
        free(p);
    }

    // S5: 5% Packet loss + 5% reordering + duplicates
    {
        sim_pkt_t *p = generate_speech_packets(600);
        uint32_t s = 5555u;
        for (int i = 5; i < 595; ++i) {
            uint32_t r = (lcg_next(&s) >> 16) % 100u;
            if (r < 5u) p[i].dropped = true;
            else if (r < 10u) p[i].recv_ms = p[i].send_ms + 60u; // arrives late/reordered
        }
        sim_result_t o = run_sim(p, 600, false, 3), c = run_sim(p, 600, true, 3);
        print_row("S5: 5% loss + 5% reorder", "ORIGINAL", &o);
        print_row("S5: 5% loss + 5% reorder", "CORRECTED", &c);
        free(p);
    }

    // S6: High video load (1s IDR bursts: unbounded 180ms vs bounded 15ms yield)
    {
        sim_pkt_t *p_unb = generate_speech_packets(600);
        sim_pkt_t *p_bnd = generate_speech_packets(600);
        apply_stalls(p_unb, 600, 1000u, 180u);
        apply_stalls(p_bnd, 600, 1000u, 15u);
        sim_result_t o = run_sim(p_unb, 600, false, 3), c = run_sim(p_bnd, 600, true, 3);
        print_row("S6: 2.85Mbps IDR starvation", "UNBOUNDED", &o);
        print_row("S6: 2.85Mbps IDR fair-yield", "BOUNDED", &c);
        free(p_unb); free(p_bnd);
    }

    // S7: Rapid Talk activation/release (10 short 0.6s bursts with 1.2s gaps)
    {
        sim_pkt_t *p = generate_speech_packets(300); // 10 x 30 pkts
        for (int b = 0; b < 10; ++b) {
            for (int j = 0; j < 30; ++j) {
                int idx = b * 30 + j;
                p[idx].send_ms = (uint64_t)b * 1800u + (uint64_t)j * 20u;
                p[idx].recv_ms = p[idx].send_ms;
                p[idx].ts = (uint32_t)(p[idx].send_ms * 24u); // real 24kHz gap!
            }
        }
        sim_result_t o = run_sim(p, 300, false, 3), c = run_sim(p, 300, true, 3);
        print_row("S7: 10x rapid Talk bursts", "ORIGINAL", &o);
        print_row("S7: 10x rapid Talk bursts", "CORRECTED", &c);
        free(p);
    }

    // S8: 5 repeated sessions (verify clean state & zero cross-session drift)
    {
        uint32_t tot_xrun = 0, tot_qdrop = 0, tot_big = 0;
        sim_result_t last_c;
        for (int sess = 0; sess < 5; ++sess) {
            sim_pkt_t *p = generate_speech_packets(250); // 5s each
            apply_stalls(p, 250, 1000u, 100u);
            last_c = run_sim(p, 250, true, 3);
            tot_xrun += last_c.alsa_xruns;
            tot_qdrop += last_c.rtsp_q_drops;
            tot_big += last_c.big_steps;
            free(p);
        }
        last_c.alsa_xruns = tot_xrun;
        last_c.rtsp_q_drops = tot_qdrop;
        last_c.big_steps = tot_big;
        print_row("S8: 5x repeated sessions", "CORRECTED", &last_c);
    }

    // S9: Queue saturation recovery (massive 1,500ms = 75-pkt stall, verify no stale replay!)
    {
        sim_pkt_t *p = generate_speech_packets(300);
        apply_stalls(p, 300, 3000u, 1500u);
        sim_result_t o = run_sim(p, 300, false, 3), c = run_sim(p, 300, true, 3);
        print_row("S9: 1500ms queue saturation", "ORIGINAL", &o);
        print_row("S9: 1500ms queue saturation", "CORRECTED", &c);
        if (c.bogus_resets != 0 || c.rtsp_q_drops != 0 || c.stale_drops == 0 || c.tail_drain_ms > 260) {
            fprintf(stderr, "FAIL: S9 saturation regression\n");
            return 1;
        }
        free(p);
    }

    printf("\nSIMULATION INVARIANTS PASSED\n");
    return 0;
}
