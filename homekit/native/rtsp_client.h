#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef void (*rtsp_rtp_cb)(const uint8_t *rtp, size_t len, void *ctx);
typedef bool (*rtsp_has_pending_cb)(void *ctx);
typedef unsigned (*rtsp_drain_step_cb)(unsigned max_pkts, uint64_t deadline_us, void *ctx);

// Load and validate owner-only (0600) private RTSP config file.
// Returns true on success; never logs credentials.
bool rtsp_client_configure(const char *conf_path, rtsp_rtp_cb on_video, rtsp_rtp_cb on_audio, void *ctx);

// Optional incremental video drain hooks so large H.264 access units (e.g. 1080p IDRs)
// are emitted across budgeted event-loop turns. Passing max_pkts==0 clears pending cursors.
void rtsp_client_set_video_drain(rtsp_has_pending_cb has_pending,
                                 rtsp_drain_step_cb drain_step,
                                 void *ctx);

// Returns true if RTSP mode was configured (false = synthetic mode).
bool rtsp_client_enabled(void);

// Start on-demand RTSP connection (idempotent).
void rtsp_client_start(void);

// Inform loopback nest_rtsp of Apple Home's requested video bitrate (kbps) and explicit
// session state ("preview", "lowres", "constrained", "live"; optional hints sent only to
// 127.0.0.1 and safely ignored by stock nest_rtsp).
void rtsp_client_set_video_hint(uint32_t kbps, const char *mode);
void rtsp_client_set_target_bitrate(uint32_t kbps);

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

// Callback scheduling statistics accumulated since the last take call (zero-secret).
typedef struct {
    uint32_t cb_max_ms;
    uint32_t cb_over8;
    uint32_t cb_gt15;
    uint32_t cb_gt40;
    uint32_t cb_yields;
    uint32_t cb_turns;
    uint32_t rx_buf_max;
} rtsp_client_stats_t;

// Read and reset lightweight event-loop fairness / callback duration diagnostics.
void rtsp_client_take_stats(rtsp_client_stats_t *out);
