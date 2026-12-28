// Offline encoder only. Use the same fixed-point Opus build as the accessory
// and the encoding mode observed in all four logged sessions.
#include "opus.h"
#include "opus_private.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>

int main(void) {
    int err;
    OpusEncoder *enc = opus_encoder_create(24000, 1, OPUS_APPLICATION_VOIP, &err);
    assert(enc && err == OPUS_OK);
    assert(opus_encoder_ctl(enc, OPUS_SET_BITRATE(32000)) == OPUS_OK);
    assert(opus_encoder_ctl(enc, OPUS_SET_BANDWIDTH(OPUS_BANDWIDTH_SUPERWIDEBAND)) == OPUS_OK);
    assert(opus_encoder_ctl(enc, OPUS_SET_FORCE_MODE(MODE_HYBRID)) == OPUS_OK);
    int16_t pcm[480];
    while (fread(pcm, sizeof pcm, 1, stdin) == 1) {
        unsigned char buf[512];
        int n = opus_encode(enc, pcm, 480, buf, sizeof buf);
        assert(n > 1 && buf[0] == 0x68);
        for (int i = 0; i < n; i++) printf("%02x", buf[i]);
        putchar('\n');
    }
    opus_encoder_destroy(enc);
    return ferror(stdin) || ferror(stdout);
}
