// Deterministic stress envelopes, not a reconstruction of individual RTP arrivals.
#include "talk_pacer.h"
#include "talk_rx.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static uint32_t sent;
static uint64_t last;
static bool output(void *arg, const uint8_t *data, uint64_t now, bool plc) {
    talk_pacer_t *p = arg;
    if (p->burst_recovery && last) assert(now >= last + 20);
    last = now;
    assert(!plc && data);
    sent++;
    return true;
}

static void until(talk_pacer_t *p, uint64_t end) {
    while (p->next_pace_ms && p->next_pace_ms <= end)
        talk_pacer_tick(p, p->next_pace_ms, output, p);
}

static void replay(unsigned gap, unsigned n, bool recover) {
    talk_pacer_t p;
    talk_pacer_init(&p, 3);
    p.burst_recovery = recover;
    sent = last = 0;
    uint8_t pcm[160];
    uint64_t now = 100;
    unsigned total = 0;
    // 20 ms normal traffic followed by the gap and N back-to-back arrivals.
    // Repeat through ring wrap with ongoing arrivals after every dump.
    for (unsigned cycle = 0; cycle < 10; cycle++) {
        for (unsigned i = 0; i < 31; i++) {
            now += 20;
            until(&p, now);
            memset(pcm, 0xff, sizeof pcm);
            talk_pacer_push(&p, pcm, now, false, output, &p);
            total++;
        }
        now += gap;
        until(&p, now);
        for (unsigned i = 0; i < n; i++) {
            for (unsigned j = 0; j < 160; j++) pcm[j] = (uint8_t)(j + i);
            talk_pacer_push(&p, pcm, now, false, output, &p);
            total++;
        }
        talk_pacer_clamp_stale(&p);
    }
    until(&p, now + 2000);
    assert(!p.count && !p.ovf_drops && sent == p.tx_real);
    assert(total == p.tx_real + p.stale_real + p.joins);
    if (recover) {
        assert(!p.stale_real && p.lat_max_ms <= TALK_BURST_MAX_AGE_MS);
        assert(p.joins > 0);
    } else if (n > 21) assert(p.stale_real == 10 * (n - 9));
    printf("%s gap=%u burst=%u in=%u out=%u shortened_by=%u stale=%u peak_ms=%u\n",
           recover ? "recovery" : "step2/idr", gap, n, total, sent, p.joins,
           p.stale_real, p.lat_max_ms);
}

static void timing(void) {
    // Same 800 ms userspace gap. Move only the hidden kernel arrival.
    for (int i = 0; i < 5; i++) {
        talk_rx r = {0};
        talk_stamp s = {.wall_us=1000500, .kernel_us=1000000, .have_overflow=true};
        talk_observe(&r, s, 100000);
        s.wall_us += 800000;
        s.kernel_us = (uint64_t[]){1800000, 1020000, 1400000, 0, 1800000}[i];
        if (i == 4) s.wall_us += 1000000;
        s.overflow = 2;
        talk_observe(&r, s, 900000);
        assert(r.long_gaps == 1 && r.drops == 2);
        assert(r.pre_socket == (i==0) && r.queued == (i==1) && r.mixed == (i==2));
        assert(r.unknown == (i>=3) && r.jumps == (i==4));
        if (i==1) assert(r.max_age_ms == 780 && r.max_kernel_gap_ms == 20);
    }
}

static void limits(void) {
    talk_pacer_t p;
    talk_pacer_init(&p, 3);
    p.burst_recovery = true;
    uint8_t pcm[160] = {0};
    for (int i=0; i<80; i++)
        talk_pacer_push(&p, pcm, 1, i % 4 == 1, NULL, NULL);
    assert(p.count == 64 && p.ovf_drops == 15);
    talk_pacer_tick(&p, 21, NULL, NULL);
    talk_pacer_tick(&p, 41, NULL, NULL);
    assert(p.thinned_plc == 1);
    assert(talk_pacer_tick(&p, 750, NULL, NULL) == 0);
    assert(!p.count && p.stale_real && p.stale_plc);
    assert(p.tx_real+p.tx_plc+p.ovf_drops+p.stale_drops+p.thinned_plc+p.joins == 80);
    talk_pacer_clear(&p);
    assert(!p.joined_tail && !p.next_pace_ms);
}

static void endurance(void) {
    // 30 minutes of RTP time, one repeatable 39..47-packet batch per
    // 80 frames, one missing packet every 17. PLC slots stand in for the
    // decoder's output. Exercise sequence and timestamp wrap, not CPU speed.
    talk_pacer_t p;
    talk_pacer_init(&p, 3);
    p.burst_recovery = true;
    uint8_t pcm[160] = {0};
    uint16_t seq = 0;
    uint32_t ts = 0, real = 0, plc = 0;
    for (unsigned i = 0; i < 90000; ++i) {
        uint32_t n = (uint32_t[]){47,39,44,47}[(i / 80) % 4];
        uint32_t phase = i % 80;
        uint64_t arrival = 100 + 20u * (i + (phase < n ? n-1-phase : 0));
        while (p.next_pace_ms && p.next_pace_ms <= arrival)
            talk_pacer_tick(&p, p.next_pace_ms, NULL, NULL);
        if (i % 17 == 8) continue;
        uint16_t next = (uint16_t)(65530 + i);
        uint32_t stamp = UINT32_MAX - 960u + 480u*i;
        talk_rtp_decision_t rd = talk_rtp_classify(i != 0, seq, ts, next, stamp, 24000, 20);
        assert(rd.action == TALK_RTP_START || rd.action == TALK_RTP_CONTIGUOUS ||
               rd.action == TALK_RTP_LOSS);
        seq = next;
        ts = stamp;
        if (rd.plc_frames) {
            assert(rd.plc_frames == 1);
            talk_pacer_push(&p, pcm, arrival, true, NULL, NULL);
            plc++;
        }
        talk_pacer_push(&p, pcm, arrival, false, NULL, NULL);
        real++;
    }
    while (p.next_pace_ms) talk_pacer_tick(&p, p.next_pace_ms, NULL, NULL);
    assert(!p.count && !p.ovf_drops && p.lat_max_ms <= TALK_BURST_MAX_AGE_MS);
    assert(real == p.tx_real + p.joins + p.stale_real);
    assert(plc == p.tx_plc + p.thinned_plc + p.stale_plc);
    printf("RTP 1800s originals=%u out=%u joins=%u stale_real=%u PLC=%u thin=%u peak_ms=%u\n",
           real, p.tx_real, p.joins, p.stale_real, plc, p.thinned_plc, p.lat_max_ms);
    assert(p.stale_real == 0);
}

int main(int argc, char **argv) {
    assert(argc >= 3 && argc % 2);
    timing();
    limits();
    endurance();
    for (int i = 1; i < argc; i += 2) {
        unsigned gap = (unsigned)atoi(argv[i]), burst = (unsigned)atoi(argv[i+1]);
        assert(gap >= 400 && gap <= 1000 && burst >= 10 && burst <= 50);
        replay(gap, burst, false);
        replay(gap, burst, true);
    }
}
