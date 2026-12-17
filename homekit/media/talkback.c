#include "talkback.h"

static void put32(uint8_t *dst, uint32_t value) {
    for (unsigned i = 0; i < 4; i++)
        dst[i] = (uint8_t)(value >> (24 - i * 8));
}

bool talk_rtp_send(talk_rtp *rtp, const stream_slot *slot, uint64_t owner,
                   uint64_t now_ms, uint8_t channel, const uint8_t *pcmu, size_t len,
                   talk_sink sink, void *context) {
    if (!owner || slot->owner != owner || !slot->playing || !slot->speaker ||
        now_ms >= slot->deadline_ms || len != TALK_FRAME_SAMPLES)
        return false;

    uint8_t frame[TALK_TCP_BYTES] = {'$', channel, TALK_RTP_BYTES >> 8,
                                     TALK_RTP_BYTES & 255};
    uint8_t *packet = frame + 4;
    packet[0] = 0x80;
    packet[1] = rtp->start ? 0x80 : 0; /* PCMU static PT 0 */
    packet[2] = (uint8_t)(rtp->sequence >> 8);
    packet[3] = (uint8_t)rtp->sequence;
    put32(packet + 4, rtp->timestamp);
    put32(packet + 8, rtp->ssrc);
    for (unsigned i = 0; i < TALK_FRAME_SAMPLES; i++)
        packet[12 + i] = pcmu[i];

    rtp->sequence++;
    rtp->timestamp += TALK_FRAME_SAMPLES;
    const bool queued = sink(context, frame, sizeof(frame));
    rtp->start = !queued;
    return queued;
}
