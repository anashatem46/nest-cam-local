#ifndef NEST_AUDIO_H
#define NEST_AUDIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define NEST_AUDIO_STATUS "/tmp/nest_audio.capabilities"
#define AUDIO_CAPTURE 1
#define AUDIO_PLAYBACK 2
#define AUDIO_RTP_RATE 8000
#define AUDIO_PACKET_SAMPLES 160

typedef enum {
    MIC_CH_AUTO = 0,
    MIC_CH_LEFT = 1,
    MIC_CH_RIGHT = 2,
    MIC_CH_MIX = 3
} mic_channel_t;

void audio_set_mic_channel(mic_channel_t mode);
mic_channel_t audio_get_mic_channel(void);
int audio_open(int requested);
void audio_close(void);
size_t audio_capture(uint8_t *packet, size_t samples);
/* Sets *overrun when the ALSA capture buffer overran (samples were lost). */
size_t audio_capture_ex(uint8_t *packet, size_t samples, bool *overrun);

/* Mic sound the ALSA capture buffer holds while the main loop is busy elsewhere.
 * 2000 ms (100 x 20 ms periods) absorbs both 1 s IDR Wi-Fi stalls and full-frame
 * on-demand JPEG encodes within ambarella_pcm's 128-period (2560 ms) hardware limit. */
#define AUDIO_CAPTURE_BUFFER_MS  2000
#define AUDIO_CAPTURE_PERIOD_MS  20

/* Speaker playback ring buffer in 20 ms periods + 80 ms start threshold + 5 ms onset ramp. */
#define AUDIO_PLAYBACK_BUFFER_MS 800
#define AUDIO_PLAYBACK_PERIOD_MS 20
#define AUDIO_PLAYBACK_START_MS  80
#define AUDIO_RAMP_SAMPLES       40

/* RTP clock for the next mic packet. The clock advances by exactly one packet of
 * samples per packet sent, so sound buffered during a stalled loop keeps its place
 * in time. It restarts from the wall clock only at stream start or after an overrun. */
static inline uint32_t audio_rtp_clock(uint32_t prev_ts, bool have_prev, bool overrun,
                                       uint32_t now_ms) {
    if (!have_prev || overrun) return now_ms * (AUDIO_RTP_RATE / 1000);
    return prev_ts;
}
size_t audio_play(const uint8_t *packet, size_t samples);
void audio_start_pending(void);
void audio_stop_playback(void);

#endif
