#ifndef NEST_TALKBACK_H
#define NEST_TALKBACK_H

#include "session.h"

#define TALK_FRAME_SAMPLES 160
#define TALK_RTP_BYTES (12 + TALK_FRAME_SAMPLES)
#define TALK_TCP_BYTES (4 + TALK_RTP_BYTES)

typedef struct {
    uint32_t ssrc, timestamp;
    uint16_t sequence;
    bool start;
} talk_rtp;

typedef bool (*talk_sink)(void *context, const uint8_t *packet, size_t len);

/* Caller authenticates the incoming HomeKit stream, decodes/resamples it to
 * 8 kHz mono PCMU, and supplies a nonblocking sink for a negotiated speaker
 * TCP transport with the negotiated RTP channel. Initialize sequence, timestamp and SSRC per transport. Set
 * start=true at the start of a talk burst. This layer performs no I/O. */
bool talk_rtp_send(talk_rtp *rtp, const stream_slot *slot, uint64_t owner,
                   uint64_t now_ms, uint8_t channel, const uint8_t *pcmu, size_t len,
                   talk_sink sink, void *context);
#endif
