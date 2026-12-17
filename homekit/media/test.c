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
    printf("PASS source=%zu client=%zu\n",sizeof s,sizeof a);
}
