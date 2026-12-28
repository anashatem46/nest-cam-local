#include "relay.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static relay_source s;
static uint16_t seq=65534;
static uint32_t ts=UINT32_MAX-2999;

static relay_result feed(unsigned h, unsigned b, size_t n, bool marker) {
    uint8_t p[PACKET_LIMIT]={128,96|(marker?128:0),seq>>8,seq,
        ts>>24,ts>>16,ts>>8,ts,0,0,0,4,h,b};
    ++seq;
    for (size_t i=14;i<n;++i) p[i]=42;
    return relay_feed(&s,p,n);
}

typedef struct {
    uint16_t next;
    unsigned packets, markers, bytes;
    bool fail;
} sink;

static bool check(void *arg, uint8_t *p, size_t n) {
    sink *a=arg;
    assert(n<=256 && n>=13 && p[0]==128 && (p[1]&127)==99);
    assert((p[2]<<8|p[3])==a->next++);
    assert(p[4]==ts>>24 && p[5]==(uint8_t)(ts>>16) &&
           p[6]==(uint8_t)(ts>>8) && p[7]==(uint8_t)ts);
    assert(p[11]==55);
    ++a->packets;
    if (p[1]&128) ++a->markers;
    if (p[12]==0x7c) {
        assert((p[13]&31)==5);
        assert(!!(p[13]&128)==(a->bytes==0));
        assert(!!(p[13]&64)==!!(p[1]&128));
        for (size_t i=14;i<n;++i) assert(p[i]==42);
        a->bytes+=(unsigned)n-14;
    }
    memset(p+12,0,n-12+AUTH_SPACE);
    return !a->fail;
}

typedef struct {
    uint8_t pkts[64][PACKET_LIMIT];
    size_t lens[64];
    unsigned count;
    unsigned fail_at; /* 0 = never fail, 1-based packet index to fail */
} capture;

static bool cap_out(void *arg, uint8_t *p, size_t n) {
    capture *c = arg;
    assert(c->count < 64 && n <= PACKET_LIMIT);
    if (c->fail_at && c->count + 1 == c->fail_at)
        return false;
    memcpy(c->pkts[c->count], p, n);
    c->lens[c->count] = n;
    c->count++;
    memset(p + 12, 0xaa, n - 12 + AUTH_SPACE);
    return true;
}

static void test_incremental_parity(void) {
    /* Build a large 1080p-style IDR AU: SPS + PPS + 32 KB IDR + trailing SEI/SPS
     * and prove byte-for-byte identity between whole-AU relay_emit() and
     * incremental relay_emit_step() for max_packets = 1, 2, 3, 6. */
    static relay_source rs;
    memset(&rs, 0, sizeof rs);
    uint16_t in_seq = 1000;
    uint32_t in_ts = 0x12345678u;

    /* Helper to feed custom packet */
    uint8_t pkt[PACKET_LIMIT];
    /* 1. SPS (24 bytes) */
    memset(pkt, 0, 36);
    pkt[0] = 0x80; pkt[1] = 96;
    pkt[2] = in_seq >> 8; pkt[3] = in_seq++;
    pkt[4] = in_ts >> 24; pkt[5] = in_ts >> 16; pkt[6] = in_ts >> 8; pkt[7] = in_ts;
    pkt[11] = 9;
    pkt[12] = 0x67;
    for (size_t i = 13; i < 36; ++i) pkt[i] = (uint8_t)(i * 3);
    assert(relay_feed(&rs, pkt, 36) == MORE);

    /* 2. PPS (10 bytes) */
    pkt[2] = in_seq >> 8; pkt[3] = in_seq++;
    pkt[12] = 0x68;
    for (size_t i = 13; i < 22; ++i) pkt[i] = (uint8_t)(i * 5);
    assert(relay_feed(&rs, pkt, 22) == MORE);

    /* 3. Large 32,000-byte IDR NAL arriving as FU-A fragments */
    size_t rem = 32000;
    uint8_t val = 1;
    bool first = true;
    while (rem > 0) {
        size_t chunk = rem > 1200 ? 1200 : rem;
        bool last = (chunk == rem);
        pkt[1] = 96 | (last ? 0x80 : 0);
        pkt[2] = in_seq >> 8; pkt[3] = in_seq++;
        pkt[12] = 0x7c; /* F=0, NRI=3, Type=28 (FU-A) */
        pkt[13] = 5 | (first ? 0x80 : 0) | (last ? 0x40 : 0);
        for (size_t i = 0; i < chunk; ++i) pkt[14 + i] = val++;
        relay_result rr = relay_feed(&rs, pkt, 14 + chunk);
        assert(rr == (last ? READY : MORE));
        rem -= chunk;
        first = false;
    }

    /* Whole-AU reference capture (recovery path: unsynced -> emits SPS, PPS, 24 FU-A IDR pkts) */
    static capture ref, inc;
    memset(&ref, 0, sizeof ref);
    relay_client cref = {.ssrc = 0xdeadbeefu, .seq = 65530, .mtu = 1378, .pt = 99, .synced = false};
    assert(relay_emit(&rs, &cref, cap_out, &ref));
    assert(cref.synced && cref.generation == rs.generation);
    assert(ref.count == 2 + 24); /* SPS + PPS + ceil(32000 / 1364) = 26 pkts */
    /* Verify marker bit ONLY on final packet, S=1 only on pkt 2, E=1 only on last pkt */
    for (unsigned k = 0; k < ref.count; ++k) {
        bool m = (ref.pkts[k][1] & 0x80) != 0;
        assert(m == (k + 1 == ref.count));
        if (k >= 2) {
            assert(ref.pkts[k][12] == 0x7c && (ref.pkts[k][13] & 31) == 5);
            assert(!!(ref.pkts[k][13] & 0x80) == (k == 2));
            assert(!!(ref.pkts[k][13] & 0x40) == (k + 1 == ref.count));
        }
    }

    /* Compare incremental step sizes 1, 2, 3, 6 (both unsynced recovery and synced path) */
    const unsigned steps[] = {1, 2, 3, 6};
    for (size_t si = 0; si < sizeof steps / sizeof steps[0]; ++si) {
        unsigned step = steps[si];
        memset(&inc, 0, sizeof inc);
        relay_client cinc = {.ssrc = 0xdeadbeefu, .seq = 65530, .mtu = 1378, .pt = 99, .synced = false};
        relay_emit_cursor cur;
        assert(relay_emit_begin(&rs, &cinc, &cur));
        assert(cur.active && !cinc.synced);
        unsigned calls = 0;
        int rc = 0;
        while (rc == 0) {
            unsigned em = 0;
            rc = relay_emit_step(&rs, &cinc, &cur, cap_out, &inc, step, &em);
            assert(rc == 0 || rc == 1);
            assert(em >= 1 && em <= step);
            if (rc == 0) assert(cur.active && !cinc.synced);
            calls++;
        }
        assert(rc == 1 && !cur.active && cinc.synced && cinc.generation == cref.generation);
        assert(cinc.seq == cref.seq);
        assert(inc.count == ref.count);
        assert(calls == (ref.count + step - 1) / step);
        for (unsigned k = 0; k < ref.count; ++k) {
            assert(inc.lens[k] == ref.lens[k]);
            assert(memcmp(inc.pkts[k], ref.pkts[k], ref.lens[k]) == 0);
        }
    }

    /* Mid-AU failure must abort cursor cleanly and leave client unsynced */
    memset(&inc, 0, sizeof inc);
    inc.fail_at = 7;
    relay_client cfail = {.ssrc = 0xdeadbeefu, .seq = 100, .mtu = 1378, .pt = 99, .synced = false};
    relay_emit_cursor fcur;
    assert(relay_emit_begin(&rs, &cfail, &fcur));
    unsigned em1 = 0, em2 = 0;
    assert(relay_emit_step(&rs, &cfail, &fcur, cap_out, &inc, 4, &em1) == 0 && em1 == 4);
    assert(relay_emit_step(&rs, &cfail, &fcur, cap_out, &inc, 4, &em2) == -1 && em2 == 2);
    assert(!fcur.active && !cfail.synced);

    /* Generation mismatch mid-AU must fail closed */
    relay_client cgen = {.ssrc = 0xdeadbeefu, .seq = 200, .mtu = 1378, .pt = 99, .synced = false};
    relay_emit_cursor gcur;
    memset(&inc, 0, sizeof inc);
    assert(relay_emit_begin(&rs, &cgen, &gcur));
    assert(relay_emit_step(&rs, &cgen, &gcur, cap_out, &inc, 2, &em1) == 0 && em1 == 2);
    rs.generation++;
    assert(relay_emit_step(&rs, &cgen, &gcur, cap_out, &inc, 2, &em2) == -1 && em2 == 0);
    assert(!gcur.active && !cgen.synced);
}

int main(void) {
    relay_client a={.ssrc=55,.seq=65534,.mtu=256,.pt=99}, b=a;
    sink fast={.next=a.seq}, slow={.next=b.seq,.fail=true};
    assert(feed(0x41,1,14,true)==READY);
    assert(!relay_emit(&s,&a,check,&fast) && !fast.packets);
    ts+=3000;
    assert(feed(0x67,1,16,false)==MORE);
    assert(feed(0x68,1,15,false)==MORE);
    assert(feed(0x7c,0x85,1412,false)==MORE);
    assert(feed(0x7c,0x45,314,true)==READY);
    assert(!relay_emit(&s,&b,check,&slow));
    assert(relay_emit(&s,&a,check,&fast));
    assert(fast.markers==1 && fast.packets==10 && fast.bytes==1698);
    slow.fail=false;
    for (int i=0;i<100000;++i) {
        ts+=3000;
        assert(feed(0x41,9,16,true)==READY);
        assert(!relay_emit(&s,&b,check,&slow));
        assert(relay_emit(&s,&a,check,&fast));
    }
    assert(slow.packets==1 && fast.markers==100001);
    ts+=3000;
    assert(feed(0x65,42,15,true)==READY);
    assert(relay_emit(&s,&b,check,&slow));
    assert(slow.packets==4 && slow.markers==1);
    ts+=3000;
    ++seq;
    assert(feed(0x41,1,15,true)==LOST);
    ts+=3000;
    assert(feed(0x41,1,15,true)==READY);
    assert(!relay_emit(&s,&a,check,&fast));
    ts+=3000;
    assert(feed(0x7c,0x45,16,true)==LOST);
    ts+=3000;
    for (int i=0;i<NAL_LIMIT;++i) assert(feed(1,1,15,false)==MORE);
    assert(feed(1,1,15,true)==LOST);
    ts+=3000;
    assert(feed(0x7c,0x85,1412,false)==MORE);
    for (int i=1;i<140;++i) assert(feed(0x7c,5,1412,false)==MORE);
    assert(feed(0x7c,5,1412,false)==LOST);
    assert(relay_feed(&s,NULL,0)==LOST);
    bool motion;
    assert(motion_parse("1 123\n",6,&motion) && motion);
    assert(!motion_parse("0 123",5,&motion) && motion);
    assert(motion_parse("0 123\n",6,&motion) && !motion);
    test_incremental_parity();
    printf("PASS source=%zu client=%zu cursor=%zu\n",sizeof s,sizeof a,sizeof(relay_emit_cursor));
}
