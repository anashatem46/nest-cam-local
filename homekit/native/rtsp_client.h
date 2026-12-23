#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef void (*rtsp_rtp_cb)(const uint8_t *rtp, size_t len, void *ctx);

// Load and validate owner-only (0600) private RTSP config file.
// Returns true on success; never logs credentials.
bool rtsp_client_configure(const char *conf_path, rtsp_rtp_cb on_video, rtsp_rtp_cb on_audio, void *ctx);

// Returns true if RTSP mode was configured (false = synthetic mode).
bool rtsp_client_enabled(void);

// Start on-demand RTSP connection (idempotent).
void rtsp_client_start(void);

// Send TEARDOWN if active and close TCP socket immediately.
void rtsp_client_stop(void);

// Full teardown and credential zeroing on process exit.
void rtsp_client_shutdown(void);

// Returns true when RTSP is actively playing and track3 speaker backchannel is ready.
bool rtsp_client_speaker_ready(void);

// Returns the negotiated TCP interleaved RTP channel for the speaker backchannel.
uint8_t rtsp_client_speaker_channel(void);

// Queue a complete RFC 2326 '$' interleaved speaker RTP frame non-blockingly.
bool rtsp_client_send_speaker(const uint8_t *frame, size_t len);
