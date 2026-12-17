#ifndef NEST_SESSION_H
#define NEST_SESSION_H
#include "relay.h"
/* One entry per HAP stream management service. A connection token is
 * assigned AFTER Pair Verify and is unique until process exit. Never use
 * an address or recycled file descriptor. No secret material in this table. */
typedef struct {
    uint64_t owner, deadline_ms;
    uint8_t id[16];
    bool playing, speaker;
    relay_client video;
    void *transport;
    void (*release)(void *);
} stream_slot;
typedef struct { stream_slot slots[2]; } session_pool;
stream_slot *reserve(session_pool *,uint64_t,const uint8_t[16],uint64_t);
bool activate(stream_slot *,uint64_t,const uint8_t[16],uint64_t,relay_client,void *,void (*)(void *));
bool feedback(stream_slot *,uint64_t,uint64_t);
bool talk(session_pool *,uint64_t,const uint8_t[16],bool);
bool end_stream(session_pool *,uint64_t,const uint8_t[16]);
void sweep(session_pool *,uint64_t,uint64_t);
#endif
