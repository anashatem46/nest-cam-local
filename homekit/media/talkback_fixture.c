/* Exercise the unchanged camera RTP speaker receiver with an in-memory sink. */
#include <assert.h>
#include <stdio.h>
#include "talkback.h"

#define main camera_main
#include "../../nest_rtsp/nest_rtsp.c"
#undef main

void audio_stop_playback(void) {}

static bool deliver(void *context, const uint8_t *packet, size_t len) {
    rtsp_client_t *receiver = context;
    const rtsp_track_t *speaker = &receiver->tracks[TRACK_SPEAKER];
    assert(speaker->setup && speaker->use_tcp);
    assert(len == TALK_TCP_BYTES && packet[0] == '$' && packet[1] == speaker->rtp_chan);
    assert((size_t)(packet[2] * 256 + packet[3]) == len - 4);
    receive_talk_rtp(receiver, packet + 4, len - 4);
    return true;
}

static bool full(void *context, const uint8_t *packet, size_t len) {
    (void)context;
    assert(len == TALK_TCP_BYTES && packet[0] == '$' && (packet[5] & 0x7f) == 0);
    return false;
}

int main(void) {
    uint8_t pcmu[TALK_FRAME_SAMPLES];
    rtsp_client_t receiver = {.playing = true};
    receiver.tracks[TRACK_SPEAKER] = (rtsp_track_t){.setup = true, .use_tcp = true, .rtp_chan = 4};
    stream_slot owner = {.owner = 1, .deadline_ms = 5000, .playing = true, .speaker = true};
    talk_rtp tx = {.ssrc = 123, .sequence = 65535, .timestamp = UINT32_MAX - 79, .start = true};

    assert(!talk_rtp_send(&tx, &owner, 2, 0, 4, pcmu, sizeof(pcmu), deliver, &receiver));
    assert(!talk_rtp_send(&tx, &owner, 1, 5000, 4, pcmu, sizeof(pcmu), deliver, &receiver));
    assert(!talk_rtp_send(&tx, &owner, 1, 0, 4, pcmu, sizeof(pcmu) - 1, deliver, &receiver));
    assert(tx.sequence == 65535);
    size_t frames = 0;
    size_t n;
    while ((n = fread(pcmu, 1, sizeof(pcmu), stdin)) != 0) {
        assert(n == sizeof(pcmu));
        assert(talk_rtp_send(&tx, &owner, 1, 0, 4, pcmu, sizeof(pcmu), deliver, &receiver));
        assert(g_talker == &receiver && g_talk_len == sizeof(pcmu));
        assert(memcmp(g_talk_queue, pcmu, sizeof(pcmu)) == 0);
        assert(fwrite(g_talk_queue, 1, g_talk_len, stdout) == g_talk_len);
        g_talk_len = 0; /* mock speaker drained this frame */
        frames++;
    }
    assert(!ferror(stdin) && frames >= 2);
    assert(receiver.tracks[TRACK_SPEAKER].receive_packets == frames);
    assert(tx.timestamp == (uint32_t)(UINT32_MAX - 79 + frames * TALK_FRAME_SAMPLES));
    const uint16_t seq = tx.sequence;
    assert(!talk_rtp_send(&tx, &owner, 1, 1, 4, pcmu, sizeof(pcmu), full, NULL));
    assert(tx.sequence == (uint16_t)(seq + 1) && tx.start);
    release_talker();
    assert(!g_talker && !g_talk_len);
    return 0;
}
