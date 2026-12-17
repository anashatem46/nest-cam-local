#include "session.h"
static bool same(const stream_slot *s,const uint8_t *id) {
    for (unsigned j=0;j<16;j++) if (s->id[j]!=id[j]) return false;
    return true;
}

static void drop(stream_slot *s) {
    void (*release)(void *)=s->release;
    void *transport=s->transport;
    *s=(stream_slot){0};
    if (release) release(transport);
}

/* Monotonic millisecond input. Pass owner=0 for the timer tick. */
void sweep(session_pool *p,uint64_t owner,uint64_t now) {
    for (unsigned i=0;i<2;i++) {
        stream_slot *s=&p->slots[i];
        if (s->owner && (s->owner==owner || now>=s->deadline_ms)) drop(s);
    }
}

stream_slot *reserve(session_pool *p,uint64_t owner,const uint8_t id[16],uint64_t now) {
    if (!owner) return NULL;
    sweep(p,0,now);
    stream_slot *free_slot=NULL;
    for (unsigned i=0;i<2;i++) {
        stream_slot *s=&p->slots[i];
        if (!s->owner) free_slot=s;
        else if (same(s,id)) return NULL;
    }
    if (!free_slot) return NULL;
    free_slot->owner=owner;
    free_slot->deadline_ms=now+10000;
    for (unsigned j=0;j<16;j++) free_slot->id[j]=id[j];
    return free_slot;
}

/* Caller retains transport on failure. It owns all key material and sockets. */
bool activate(stream_slot *s,uint64_t owner,const uint8_t id[16],uint64_t now,
              relay_client video,void *transport,void (*release)(void *)) {
    if (!owner || owner!=s->owner || !same(s,id) || s->playing ||
        now>=s->deadline_ms || !transport || !release || video.pt<96 ||
        video.pt>127 || video.mtu<256 || video.mtu>PACKET_LIMIT) return false;
    video.synced=false;
    s->video=video;
    s->playing=true;
    s->transport=transport;
    s->release=release;
    s->deadline_ms=now+30000;
    return true;
}

/* Only after authenticated inbound RTCP, never on outbound packets. */
bool feedback(stream_slot *s,uint64_t owner,uint64_t now) {
    if (!s->playing || s->owner!=owner || now>=s->deadline_ms) return false;
    s->deadline_ms=now+30000;
    return true;
}

bool talk(session_pool *p,uint64_t owner,const uint8_t id[16],bool enable) {
    stream_slot *match=NULL;
    for (unsigned i=0;i<2;i++) {
        stream_slot *s=&p->slots[i];
        if (s->playing && owner==s->owner && same(s,id)) match=s;
        else if (enable && s->speaker) return false;
    }
    if (!match) return false;
    match->speaker=enable;
    return true;
}

bool end_stream(session_pool *p,uint64_t owner,const uint8_t id[16]) {
    for (unsigned i=0;i<2;i++) {
        stream_slot *s=&p->slots[i];
        if (owner && owner==s->owner && same(s,id)) {
            drop(s);
            return true;
        }
    }
    return false;
}
