#include "nest_audio.h"

#include <errno.h>
#include <sound/asound.h>
#include <stdio.h>

#ifndef ESTRPIPE
#define ESTRPIPE EPIPE
#endif

/* PCM API exported by the firmware's libasound.so.2. */
typedef struct _snd_pcm snd_pcm_t;
typedef struct _snd_pcm_sw_params snd_pcm_sw_params_t;
typedef struct _snd_pcm_hw_params snd_pcm_hw_params_t;
extern int snd_pcm_open(snd_pcm_t **, const char *, int, int);
extern int snd_pcm_close(snd_pcm_t *);
extern int snd_pcm_set_params(snd_pcm_t *, snd_pcm_format_t, snd_pcm_access_t,
                              unsigned, unsigned, int, unsigned);
extern int snd_pcm_hw_params_malloc(snd_pcm_hw_params_t **);
extern void snd_pcm_hw_params_free(snd_pcm_hw_params_t *);
extern int snd_pcm_hw_params_any(snd_pcm_t *, snd_pcm_hw_params_t *);
extern int snd_pcm_hw_params_set_access(snd_pcm_t *, snd_pcm_hw_params_t *, snd_pcm_access_t);
extern int snd_pcm_hw_params_set_format(snd_pcm_t *, snd_pcm_hw_params_t *, snd_pcm_format_t);
extern int snd_pcm_hw_params_set_channels(snd_pcm_t *, snd_pcm_hw_params_t *, unsigned);
extern int snd_pcm_hw_params_set_rate(snd_pcm_t *, snd_pcm_hw_params_t *, unsigned, int);
extern int snd_pcm_hw_params_set_period_time_near(snd_pcm_t *, snd_pcm_hw_params_t *, unsigned *, int *);
extern int snd_pcm_hw_params_set_buffer_time_near(snd_pcm_t *, snd_pcm_hw_params_t *, unsigned *, int *);
extern int snd_pcm_hw_params(snd_pcm_t *, snd_pcm_hw_params_t *);
extern int snd_pcm_start(snd_pcm_t *);
extern snd_pcm_state_t snd_pcm_state(snd_pcm_t *);
extern int snd_pcm_drop(snd_pcm_t *);
extern int snd_pcm_prepare(snd_pcm_t *);
extern int snd_pcm_sw_params_malloc(snd_pcm_sw_params_t **);
extern void snd_pcm_sw_params_free(snd_pcm_sw_params_t *);
extern int snd_pcm_sw_params_current(snd_pcm_t *, snd_pcm_sw_params_t *);
extern int snd_pcm_sw_params_set_start_threshold(snd_pcm_t *, snd_pcm_sw_params_t *,
                                                 snd_pcm_uframes_t);
extern int snd_pcm_sw_params(snd_pcm_t *, snd_pcm_sw_params_t *);
extern snd_pcm_sframes_t snd_pcm_readi(snd_pcm_t *, void *, snd_pcm_uframes_t);
extern snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t *, const void *, snd_pcm_uframes_t);
extern const char *snd_strerror(int);

#define PCM_NONBLOCK 1
#define HW_RATE AUDIO_RTP_RATE
#define HW_CHANNELS 2
#define PCM_START_FRAMES (HW_RATE * AUDIO_PLAYBACK_START_MS / 1000)

#ifndef NEST_HWVER_PATH
#define NEST_HWVER_PATH "/mnt/dropcam/hwver"
#endif

static snd_pcm_t *capture;
static snd_pcm_t *playback;
static size_t playback_pending;
static size_t playback_ramp_pos;
static mic_channel_t mic_channel_cfg = MIC_CH_AUTO;
static mic_channel_t mic_channel_eff = MIC_CH_LEFT;

static mic_channel_t detect_hwver_mic_channel(void) {
    int hwver = 0;
    FILE *f = fopen(NEST_HWVER_PATH, "r");
    if (f) {
        if (fscanf(f, "%d", &hwver) != 1) hwver = 0;
        fclose(f);
    }
    /* Verified on Indoor hwver 4: left slot carries full multi-bit PCM, right slot is 0. */
    if (hwver == 4) return MIC_CH_LEFT;
    return MIC_CH_AUTO;
}

void audio_set_mic_channel(mic_channel_t mode) {
    mic_channel_cfg = mode;
    mic_channel_eff = (mode == MIC_CH_AUTO) ? detect_hwver_mic_channel() : mode;
}

mic_channel_t audio_get_mic_channel(void) {
    return mic_channel_eff;
}

/* Configure ALSA hardware ring buffer in explicit 20 ms periods so the single-threaded
 * main loop can stall (JPEG encode, Wi-Fi sending video) without capture overruns or
 * speaker underruns. snd_pcm_set_params would force each period to buffer / 4. */
static int set_pcm_params(snd_pcm_t *pcm, unsigned period_ms, unsigned buffer_ms) {
    snd_pcm_hw_params_t *hw;
    unsigned period_us = period_ms * 1000;
    unsigned buffer_us = buffer_ms * 1000;
    int err = snd_pcm_hw_params_malloc(&hw);
    if (err < 0) return err;
    if ((err = snd_pcm_hw_params_any(pcm, hw)) >= 0 &&
        (err = snd_pcm_hw_params_set_access(pcm, hw, SNDRV_PCM_ACCESS_RW_INTERLEAVED)) >= 0 &&
        (err = snd_pcm_hw_params_set_format(pcm, hw, SNDRV_PCM_FORMAT_S16_LE)) >= 0 &&
        (err = snd_pcm_hw_params_set_channels(pcm, hw, HW_CHANNELS)) >= 0 &&
        (err = snd_pcm_hw_params_set_rate(pcm, hw, HW_RATE, 0)) >= 0 &&
        (err = snd_pcm_hw_params_set_period_time_near(pcm, hw, &period_us, NULL)) >= 0 &&
        (err = snd_pcm_hw_params_set_buffer_time_near(pcm, hw, &buffer_us, NULL)) >= 0)
        err = snd_pcm_hw_params(pcm, hw);
    snd_pcm_hw_params_free(hw);
    return err;
}

static snd_pcm_t *open_pcm(int direction) {
    snd_pcm_t *pcm = NULL;
    int err = snd_pcm_open(&pcm, "hw:0,0", direction, PCM_NONBLOCK);
    if (err >= 0 && direction == SNDRV_PCM_STREAM_CAPTURE) {
        err = set_pcm_params(pcm, AUDIO_CAPTURE_PERIOD_MS, AUDIO_CAPTURE_BUFFER_MS);
        if (err >= 0) err = snd_pcm_start(pcm);
    } else if (err >= 0) {
        err = set_pcm_params(pcm, AUDIO_PLAYBACK_PERIOD_MS, AUDIO_PLAYBACK_BUFFER_MS);
    }
    if (err >= 0 && direction != SNDRV_PCM_STREAM_CAPTURE) {
        snd_pcm_sw_params_t *params;
        err = snd_pcm_sw_params_malloc(&params);
        if (err >= 0) {
            err = snd_pcm_sw_params_current(pcm, params);
            if (err >= 0)
                err = snd_pcm_sw_params_set_start_threshold(pcm, params, PCM_START_FRAMES);
            if (err >= 0)
                err = snd_pcm_sw_params(pcm, params);
            snd_pcm_sw_params_free(params);
        }
    }
    if (err >= 0) return pcm;

    fprintf(stderr, "[audio] %s: %s\n",
            direction == SNDRV_PCM_STREAM_CAPTURE ? "capture" : "playback",
            snd_strerror(err));
    if (pcm) snd_pcm_close(pcm);
    return NULL;
}

int audio_open(int requested) {
    mic_channel_eff = (mic_channel_cfg == MIC_CH_AUTO) ? detect_hwver_mic_channel() : mic_channel_cfg;
    playback_pending = 0;
    playback_ramp_pos = 0;
    /* Both directions share I²S clocks. Set up playback before starting capture. */
    if (requested & AUDIO_PLAYBACK) playback = open_pcm(SNDRV_PCM_STREAM_PLAYBACK);
    if (requested & AUDIO_CAPTURE) capture = open_pcm(SNDRV_PCM_STREAM_CAPTURE);
    return (capture ? AUDIO_CAPTURE : 0) | (playback ? AUDIO_PLAYBACK : 0);
}

void audio_close(void) {
    if (capture) snd_pcm_close(capture);
    if (playback) snd_pcm_close(playback);
    capture = playback = NULL;
    playback_pending = 0;
    playback_ramp_pos = 0;
}

static uint8_t pcm_to_mulaw(int sample) {
    unsigned sign = sample < 0 ? 0x80 : 0;
    if (sample < 0) sample = -sample;
    if (sample > 32635) sample = 32635;
    unsigned magnitude = (unsigned)sample + 132;
    unsigned segment = 0;
    for (unsigned bits = magnitude >> 8; bits; bits >>= 1)
        segment++;
    return (uint8_t)~(sign | (segment << 4) | ((magnitude >> (segment + 3)) & 15));
}

static int16_t mulaw_to_pcm(uint8_t sample) {
    unsigned code = (uint8_t)~sample;
    int magnitude = (int)(((code & 15) * 8 + 132) << ((code >> 4) & 7)) - 132;
    return (int16_t)((code & 0x80) ? -magnitude : magnitude);
}

static inline int select_mic_sample_mode(mic_channel_t mode, int16_t left, int16_t right) {
    switch (mode) {
        case MIC_CH_LEFT:  return left;
        case MIC_CH_RIGHT: return right;
        case MIC_CH_MIX:
        default:           return ((int)left + (int)right) / 2;
    }
}

size_t audio_capture_ex(uint8_t *packet, size_t samples, bool *overrun) {
    int16_t pcm[AUDIO_PACKET_SAMPLES * HW_CHANNELS];
    if (!capture) return 0;
    if (samples > AUDIO_PACKET_SAMPLES) samples = AUDIO_PACKET_SAMPLES;
    snd_pcm_sframes_t n = snd_pcm_readi(capture, pcm, samples);
    if (n == -EPIPE || n == -ESTRPIPE) {
        if (overrun) *overrun = true;
        if (snd_pcm_prepare(capture) >= 0) snd_pcm_start(capture);
    }
    if (n <= 0) return 0;

    mic_channel_t mode = mic_channel_eff;
    if (mode == MIC_CH_AUTO) {
        bool has_l = false, has_r = false;
        for (snd_pcm_sframes_t i = 0; i < n; i++) {
            if (pcm[i * 2] != 0) has_l = true;
            if (pcm[i * 2 + 1] != 0) has_r = true;
        }
        if (has_l && !has_r) mode = MIC_CH_LEFT;
        else if (has_r && !has_l) mode = MIC_CH_RIGHT;
        else mode = MIC_CH_MIX;
    }
    for (snd_pcm_sframes_t i = 0; i < n; i++)
        packet[i] = pcm_to_mulaw(select_mic_sample_mode(mode, pcm[i * 2], pcm[i * 2 + 1]));
    return (size_t)n;
}

size_t audio_capture(uint8_t *packet, size_t samples) {
    return audio_capture_ex(packet, samples, NULL);
}

size_t audio_play(const uint8_t *packet, size_t samples) {
    int16_t pcm[AUDIO_PACKET_SAMPLES * HW_CHANNELS];
    if (!playback) return 0;
    if (samples > AUDIO_PACKET_SAMPLES) samples = AUDIO_PACKET_SAMPLES;

    size_t ramp_base = playback_ramp_pos;
    for (size_t i = 0; i < samples; i++) {
        int s = mulaw_to_pcm(packet[i]);
        size_t rpos = ramp_base + i;
        if (rpos < AUDIO_RAMP_SAMPLES)
            s = (s * (int)(rpos + 1)) / AUDIO_RAMP_SAMPLES;
        pcm[i * 2] = pcm[i * 2 + 1] = (int16_t)s;
    }

    snd_pcm_sframes_t n = snd_pcm_writei(playback, pcm, samples);
    if ((n == -EPIPE || n == -ESTRPIPE) && snd_pcm_prepare(playback) >= 0) {
        playback_pending = 0;
        playback_ramp_pos = 0;
        for (size_t i = 0; i < samples; i++) {
            int s = mulaw_to_pcm(packet[i]);
            if (i < AUDIO_RAMP_SAMPLES)
                s = (s * (int)(i + 1)) / AUDIO_RAMP_SAMPLES;
            pcm[i * 2] = pcm[i * 2 + 1] = (int16_t)s;
        }
        n = snd_pcm_writei(playback, pcm, samples);
    }
    if (n <= 0) return 0;
    if (playback_ramp_pos < AUDIO_RAMP_SAMPLES) {
        playback_ramp_pos += (size_t)n;
        if (playback_ramp_pos > AUDIO_RAMP_SAMPLES)
            playback_ramp_pos = AUDIO_RAMP_SAMPLES;
    }
    if (snd_pcm_state(playback) == SNDRV_PCM_STATE_PREPARED)
        playback_pending += (size_t)n;
    else
        playback_pending = 0;
    return (size_t)n;
}

void audio_start_pending(void) {
    if (playback_pending && snd_pcm_start(playback) >= 0)
        playback_pending = 0;
}

void audio_stop_playback(void) {
    if (!playback) return;
    playback_pending = 0;
    playback_ramp_pos = 0;
    snd_pcm_drop(playback);
    snd_pcm_prepare(playback);
}
