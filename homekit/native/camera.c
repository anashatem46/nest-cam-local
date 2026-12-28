// Standalone Native HomeKit IP Camera accessory using Apple HomeKit ADK,
// Cisco libsrtp (Mbed TLS backend), and homekit/media/{relay,session}.c.
#include "HAP.h"
#include "HAPPlatform+Init.h"
#include "HAPPlatformFileHandle.h"
#include "HAPPlatformRunLoop+Init.h"
#include "cam_fixtures.h"
#include "motion_filter.h"
#include "native.h"
#include "opus.h"
#include "relay.h"
#include "resource_guard.h"
#include "rtsp_client.h"
#include "session.h"
#include "snapshot_client.h"
#include "srtp.h"
#include "talk_pacer.h"
#include "talk_rx.h"
#include "talkback.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

// Service & characteristic IIDs for the native camera accessory.
#define kIID_CameraRTP0                     ((uint64_t)0x0030)
#define kIID_CameraRTP0_SupportedVideo      ((uint64_t)0x0031)
#define kIID_CameraRTP0_SupportedAudio      ((uint64_t)0x0032)
#define kIID_CameraRTP0_SupportedRTP        ((uint64_t)0x0033)
#define kIID_CameraRTP0_SelectedRTP         ((uint64_t)0x0034)
#define kIID_CameraRTP0_SetupEndpoints      ((uint64_t)0x0035)
#define kIID_CameraRTP0_StreamingStatus     ((uint64_t)0x0036)
#define kIID_CameraRTP0_Active              ((uint64_t)0x0037)

#define kIID_CameraRTP1                     ((uint64_t)0x0040)
#define kIID_CameraRTP1_SupportedVideo      ((uint64_t)0x0041)
#define kIID_CameraRTP1_SupportedAudio      ((uint64_t)0x0042)
#define kIID_CameraRTP1_SupportedRTP        ((uint64_t)0x0043)
#define kIID_CameraRTP1_SelectedRTP         ((uint64_t)0x0044)
#define kIID_CameraRTP1_SetupEndpoints      ((uint64_t)0x0045)
#define kIID_CameraRTP1_StreamingStatus     ((uint64_t)0x0046)
#define kIID_CameraRTP1_Active              ((uint64_t)0x0047)

#define kIID_Microphone                     ((uint64_t)0x0050)
#define kIID_Microphone_Mute                ((uint64_t)0x0051)
#define kIID_Microphone_Volume              ((uint64_t)0x0052)

#define kIID_Speaker                        ((uint64_t)0x0060)
#define kIID_Speaker_Mute                   ((uint64_t)0x0061)
#define kIID_Speaker_Volume                 ((uint64_t)0x0062)

#define kIID_MotionSensor                   ((uint64_t)0x0070)
#define kIID_MotionSensor_Detected          ((uint64_t)0x0071)
#define kIID_MotionSensor_Name              ((uint64_t)0x0072)
#define kIID_MotionSensor_StatusActive      ((uint64_t)0x0073)
#define kIID_MotionSensor_StatusFault       ((uint64_t)0x0074)

// Camera characteristic UUIDs defined in ADK HAPCharacteristicTypes.c (omitted from public header).
extern const HAPUUID kHAPCharacteristicType_SupportedVideoStreamConfiguration;
extern const HAPUUID kHAPCharacteristicType_SupportedAudioStreamConfiguration;
extern const HAPUUID kHAPCharacteristicType_SupportedRTPConfiguration;
extern const HAPUUID kHAPCharacteristicType_SelectedRTPStreamConfiguration;
extern const HAPUUID kHAPCharacteristicType_SetupEndpoints;
extern const HAPUUID kHAPCharacteristicType_StreamingStatus;
extern const HAPUUID kHAPCharacteristicType_Mute;
extern const HAPUUID kHAPCharacteristicType_Volume;
extern const HAPUUID kHAPCharacteristicType_Active;

#define kHAPCharacteristicDebugDescription_SupportedVideoStreamConfiguration "supported-video-stream-configuration"
#define kHAPCharacteristicDebugDescription_SupportedAudioStreamConfiguration "supported-audio-stream-configuration"
#define kHAPCharacteristicDebugDescription_SupportedRTPConfiguration "supported-rtp-configuration"
#define kHAPCharacteristicDebugDescription_SelectedRTPStreamConfiguration "selected-rtp-stream-configuration"
#define kHAPCharacteristicDebugDescription_SetupEndpoints "setup-endpoints"
#define kHAPCharacteristicDebugDescription_StreamingStatus "streaming-status"
#define kHAPCharacteristicDebugDescription_Mute "mute"
#ifndef kHAPCharacteristicDebugDescription_Volume
#define kHAPCharacteristicDebugDescription_Volume "volume"
#endif
#ifndef kHAPCharacteristicDebugDescription_Active
#define kHAPCharacteristicDebugDescription_Active "active"
#endif

// Reused core services from ADK DB.c (17 attributes) + 2*8 camera + 3 mic + 3 speaker + 5 motion = 44.
extern const HAPService accessoryInformationService;
extern const HAPService hapProtocolInformationService;
extern const HAPService pairingService;

static const HAPService cameraRTPService0;
static const HAPService cameraRTPService1;
static const HAPService microphoneService;
static const HAPService speakerService;
static const HAPService motionSensorService;
static const HAPTLV8Characteristic camera0StreamingStatusChar;
static const HAPTLV8Characteristic camera1StreamingStatusChar;
static const HAPUInt8Characteristic camera0ActiveChar;
static const HAPUInt8Characteristic camera1ActiveChar;
static const HAPBoolCharacteristic microphoneMuteChar;
static const HAPUInt8Characteristic microphoneVolumeChar;
static const HAPBoolCharacteristic speakerMuteChar;
static const HAPUInt8Characteristic speakerVolumeChar;
static const HAPBoolCharacteristic motionDetectedChar;
static const HAPStringCharacteristic motionNameChar;
static const HAPBoolCharacteristic motionStatusActiveChar;
static const HAPUInt8Characteristic motionStatusFaultChar;

static HAPAccessory cameraAccessory;

// ---- Helpers for little-endian / big-endian ----

static uint16_t read_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void write_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)(v >> 8);
}

static void write_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)(v >> 24);
}

static void write_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xff);
    p[2] = (uint8_t)((v >> 8) & 0xff);
    p[3] = (uint8_t)(v & 0xff);
}

static uint32_t random_nonzero_u32(void) {
    uint32_t v = 0;
    while (!v)
        HAPPlatformRandomNumberFill(&v, sizeof v);
    return v;
}

// ---- Session owner mapping (unique monotonic uint64_t per HAP session) ----

typedef struct {
    HAPSessionRef *session;
    uint64_t owner;
} session_map_entry;

static session_map_entry session_map[8];
static uint64_t next_owner_id = 1;

static uint64_t owner_for_session(HAPSessionRef *s) {
    if (!s)
        return 0;
    for (size_t i = 0; i < 8; ++i) {
        if (session_map[i].session == s)
            return session_map[i].owner;
    }
    return 0;
}

// ---- Pending SetupEndpoints & Active SRTP Transport (fixed 2-slot static pool) ----

typedef struct {
    uint8_t suite;          // 0 = AES_CM_128_HMAC_SHA1_80, 1 = AES_256_CM_HMAC_SHA1_80
    uint8_t key_len;        // 16 or 32
    uint8_t key[32];
    uint8_t salt[14];
} srtp_params_t;

typedef struct {
    bool valid;
    uint8_t status;         // 0=Success, 1=Busy, 2=Error
    bool has_session_id;
    uint8_t session_id[16];
    uint64_t owner;
    stream_slot *slot;
    struct sockaddr_in remote_video;
    struct sockaddr_in remote_audio;
    int video_fd;
    int audio_fd;
    uint16_t local_video_port;
    uint16_t local_audio_port;
    srtp_params_t ctrl_video;
    srtp_params_t ctrl_audio;
    srtp_params_t acc_video;
    srtp_params_t acc_audio;
    uint32_t acc_video_ssrc;
    uint32_t acc_audio_ssrc;
} pending_setup_t;

typedef enum {
    HK_VMODE_NONE        = 0,
    HK_VMODE_PREVIEW     = 1,
    HK_VMODE_LOW_RES     = 2,
    HK_VMODE_CONSTRAINED = 3,
    HK_VMODE_LIVE        = 4
} hk_video_mode_t;

static const char *hk_vmode_name(hk_video_mode_t m) {
    switch (m) {
    case HK_VMODE_PREVIEW:     return "preview";
    case HK_VMODE_LOW_RES:     return "lowres";
    case HK_VMODE_CONSTRAINED: return "constrained";
    case HK_VMODE_LIVE:        return "live";
    default:                   return "none";
    }
}

typedef struct {
    bool in_use;
    int svc_idx;
    stream_slot *slot;
    int video_fd;
    int audio_fd;
    HAPPlatformFileHandleRef video_handle;
    HAPPlatformFileHandleRef audio_handle;
    struct sockaddr_in remote_video;
    struct sockaddr_in remote_audio;
    srtp_t tx_ctx;
    srtp_t rx_ctx;
    srtp_t audio_tx_ctx;
    srtp_t audio_rx_ctx;
    uint32_t local_video_ssrc;
    uint32_t local_audio_ssrc;
    uint16_t video_max_bitrate;
    uint16_t req_width;
    uint16_t req_height;
    uint8_t req_fps;
    uint16_t live_ref_vbr;
    hk_video_mode_t video_mode;
    bool sps_logged;
    uint8_t audio_pt;
    uint8_t audio_ptime; // 20 or 60 ms
    uint32_t audio_sample_rate; // 16000 or 24000 Hz
    uint16_t audio_seq;
    uint32_t audio_ts;
    uint32_t pkt_count;
    uint32_t octet_count;
    uint32_t last_rtp_ts;
    HAPTime window_start;
    uint32_t window_octets, window_frames, window_send_fail, window_lost, window_wait_idr;
    uint32_t audio_pkt_count;
    uint32_t audio_octet_count;
    HAPTime next_rtcp_ms;
    uint32_t rtcp_interval_ms;
    HAPTime next_audio_rtcp_ms;
    uint32_t audio_rtcp_interval_ms;
    uint8_t audio_pack_cnt;
    uint8_t audio_pack_toc;
    uint8_t audio_pack_sizes[2];
    uint8_t audio_pack_buf[600];
    size_t audio_pack_len;
    talk_rtp talk;
    talk_pacer_t talk_pacer;
    talk_rx rx;
    HAPPlatformTimerRef beat_timer;
    HAPTime beat_due;
    HAPPlatformTimerRef talk_pace_timer;
    HAPTime last_talk_ms;
    int16_t talk_pcm8[TALK_FRAME_SAMPLES];
    size_t talk_pcm8_len;
    uint32_t talk_last_dec_samples;
    uint32_t talk_rx_pkts;
    uint32_t talk_dec_ok;
    uint32_t talk_plc_frames;
    uint32_t talk_auth_err;
    uint32_t talk_dec_err;
    uint32_t talk_tx_ok;
    uint32_t talk_tx_drop;
    uint32_t talk_silk_pkts;
    uint32_t talk_hybrid_pkts;
    uint32_t talk_celt_pkts;
    uint32_t talk_bytes;
    uint8_t talk_last_toc;
    uint32_t talk_non_apt;
    uint32_t talk_seq_gap;
    uint32_t talk_seq_ooo;
    uint32_t talk_ts_jump;
    uint32_t talk_ts_min;
    uint32_t talk_ts_max;
    uint32_t talk_ts_cnt;
    uint16_t talk_prev_seq;
    uint32_t talk_prev_ts;
    bool talk_have_prev;
    uint32_t talk_dt_min;
    uint32_t talk_dt_max;
    uint64_t talk_dt_sum;
    uint32_t talk_dt_cnt;
    uint32_t talk_jitter_fp;
    uint32_t talk_g40;
    uint32_t talk_g80;
    uint32_t talk_g400;
    uint32_t talk_rst_start;
    uint32_t talk_rst_seq;
    uint32_t talk_rst_ts;
    uint32_t talk_dec_max_ms;
    uint32_t talk_burst_max;
    uint32_t talk_min_b;
    uint32_t talk_max_b;
    uint32_t talk_dtx_pkts;
    uint32_t talk_toc_chg;
    uint32_t talk_dec_min;
    uint32_t talk_dec_max;
    uint64_t talk_pcm_sum_sq;
    uint32_t talk_pcm_n;
    uint32_t talk_pcm_zero;
    uint32_t talk_pcm_clip;
    uint32_t talk_pcm_peak;
    uint32_t talk_pcm_max_step;
    uint32_t talk_pcm_big_step;
    int16_t talk_pcm_prev;
    bool talk_pcm_have_prev;
    relay_emit_cursor video_cur;
    bool suspended;
} cam_transport_t;

static struct {
    HAPAccessoryServerRef *server;
    HAPPlatformKeyValueStoreRef kv;
    bool active[2];
    bool mic_mute;
    uint8_t mic_volume;
    bool speaker_mute;
    uint8_t speaker_volume;
    motion_filter_t motion_filter;
    resource_guard_t rg;
    bool rg_shed_secondary;
    bool rg_shed_all;
    session_pool pool;
    pending_setup_t pending[2];
    cam_transport_t transports[2];
    uint8_t selected_raw[2][256];
    size_t selected_len[2];
    HAPPlatformTimerRef frame_timer;
    HAPPlatformTimerRef audio_timer;
    HAPPlatformTimerRef sweep_timer;
    HAPPlatformTimerRef motion_timer;
    relay_source video_src;
    uint32_t src_ts;
    uint16_t src_seq;
    size_t au_idx;
    size_t nal_cursor;
    size_t opus_cursor;
    OpusEncoder *opus_enc;
    OpusDecoder *opus_dec;
    int16_t ulaw_lut[256];
    int16_t pcm8_buf[160];
    size_t pcm8_len;
    bool srtp_ready;
    bool stopping;
} cam;

// ---- Forward declarations ----

static void raise_streaming_status(int svc_idx);
static void update_frame_timer(void);

static int open_udp_socket(uint16_t *out_port) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return -1;
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fd);
        return -1;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr = bind_ip;
    addr.sin_port = 0;
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        close(fd);
        return -1;
    }
    socklen_t len = sizeof addr;
    if (getsockname(fd, (struct sockaddr *)&addr, &len) != 0) {
        close(fd);
        return -1;
    }
    *out_port = ntohs(addr.sin_port);
    return fd;
}

static void clear_pending_sockets(pending_setup_t *p) {
    if (p->video_fd >= 0) {
        close(p->video_fd);
        p->video_fd = -1;
    }
    if (p->audio_fd >= 0) {
        close(p->audio_fd);
        p->audio_fd = -1;
    }
}

static void clear_pending(int svc_idx) {
    pending_setup_t *p = &cam.pending[svc_idx];
    clear_pending_sockets(p);
    HAPRawBufferZero(p, sizeof *p);
    p->video_fd = -1;
    p->audio_fd = -1;
}

static bool init_srtp_ctx(srtp_t *ctx, srtp_ssrc_type_t dir, const srtp_params_t *sp) {
    srtp_policy_t pol;
    memset(&pol, 0, sizeof pol);
    if (sp->suite == 0 && sp->key_len == 16) {
        srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&pol.rtp);
        srtp_crypto_policy_set_aes_cm_128_hmac_sha1_80(&pol.rtcp);
    } else if (sp->suite == 1 && sp->key_len == 32) {
        srtp_crypto_policy_set_aes_cm_256_hmac_sha1_80(&pol.rtp);
        srtp_crypto_policy_set_aes_cm_256_hmac_sha1_80(&pol.rtcp);
    } else {
        return false;
    }
    uint8_t key_salt[46];
    memcpy(key_salt, sp->key, sp->key_len);
    memcpy(key_salt + sp->key_len, sp->salt, 14);
    pol.ssrc.type = dir;
    pol.key = key_salt;
    pol.window_size = 128;
    pol.allow_repeat_tx = 0;
    srtp_err_status_t st = srtp_create(ctx, &pol);
    HAPRawBufferZero(key_salt, sizeof key_salt);
    return st == srtp_err_status_ok;
}

static uint32_t isqrt64(uint64_t x) {
    uint64_t r = 0, bit = (uint64_t)1 << 62;
    while (bit > x)
        bit >>= 2;
    while (bit) {
        if (x >= r + bit) {
            x -= r + bit;
            r = (r >> 1) + bit;
        } else {
            r >>= 1;
        }
        bit >>= 2;
    }
    return (uint32_t)r;
}

static uint64_t cam_mono_us(void);

// Independently measure run-loop stalls even after an underflow stops the pacer.
static void talk_beat(HAPPlatformTimerRef timer, void *ctx) {
    cam_transport_t *t = ctx;
    HAPTime now = HAPPlatformClockGetCurrent();
    t->beat_timer = 0;
    if (timer && now > t->beat_due && now - t->beat_due > t->rx.beat_late_ms)
        t->rx.beat_late_ms = (uint32_t)(now - t->beat_due);
    if (!cam.stopping && t->in_use && now < t->last_talk_ms + 1000) {
        t->beat_due = now + 100;
        (void)HAPPlatformTimerRegister(&t->beat_timer, t->beat_due, talk_beat, t);
    }
}

static void talk_pace_stop(cam_transport_t *t) {
    if (t && t->beat_timer) {
        HAPPlatformTimerDeregister(t->beat_timer);
        t->beat_timer = 0;
    }
    if (t && t->talk_pace_timer) {
        HAPPlatformTimerDeregister(t->talk_pace_timer);
        t->talk_pace_timer = 0;
    }
}

static void log_talkback_stats(cam_transport_t *t, const char *reason) {
    if (!t)
        return;
    if (t->talk_rx_pkts || t->talk_auth_err || t->talk_dec_err || t->talk_tx_ok ||
        t->talk_tx_drop || t->talk_non_apt || t->talk_seq_ooo) {
        uint32_t avg_b = t->talk_rx_pkts ? (t->talk_bytes / t->talk_rx_pkts) : 0;
        uint32_t dt_avg = t->talk_dt_cnt ? (uint32_t)(t->talk_dt_sum / t->talk_dt_cnt) : 0;
        uint32_t jitter_ms = (t->talk_jitter_fp + 8u) >> 4;
        uint32_t rms = t->talk_pcm_n ? isqrt64(t->talk_pcm_sum_sq / t->talk_pcm_n) : 0;
        uint32_t z_pct = t->talk_pcm_n ? (uint32_t)(((uint64_t)t->talk_pcm_zero * 100u) / t->talk_pcm_n) : 0;
        uint32_t rst_tot = t->talk_rst_start + t->talk_rst_seq + t->talk_rst_ts;
        rtsp_client_stats_t rs;
        rtsp_client_take_stats(&rs);
        talk_pacer_t *tp = &t->talk_pacer;
        uint32_t lat_avg = tp->lat_cnt ? (uint32_t)(tp->lat_sum_ms / tp->lat_cnt) : 0;
        fprintf(stderr,
                "[hap] talkback(%s): rx=%u dec=%u plc=%u ok=%u(real=%u plc=%u) drop=%u auth_err=%u dec_err=%u "
                "toc=0x%02x mode(silk=%u hyb=%u celt=%u) avgB=%u\n",
                reason, t->talk_rx_pkts, t->talk_dec_ok, t->talk_plc_frames,
                t->talk_tx_ok, tp->tx_real, tp->tx_plc, t->talk_tx_drop,
                t->talk_auth_err, t->talk_dec_err, (unsigned)t->talk_last_toc,
                t->talk_silk_pkts, t->talk_hybrid_pkts, t->talk_celt_pkts, avg_b);
        fprintf(stderr,
                "[hap] talkback-diag(%s): non_apt=%u toc_chg=%u B(%u/%u/%u dtx=%u) dec(%u..%u) "
                "seq(gap=%u ooo=%u) ts(jump=%u %u..%u) rst(tot=%u start=%u seq=%u ts=%u) "
                "dt(%u/%u/%u jit=%ums g40=%u g80=%u g400=%u) "
                "pcm(rms=%u peak=%u z=%u%% clip=%u step=%u big=%u)\n",
                reason, t->talk_non_apt, t->talk_toc_chg,
                t->talk_rx_pkts ? t->talk_min_b : 0, avg_b, t->talk_max_b, t->talk_dtx_pkts,
                t->talk_dec_min, t->talk_dec_max,
                t->talk_seq_gap, t->talk_seq_ooo,
                t->talk_ts_jump, t->talk_ts_min, t->talk_ts_max,
                rst_tot, t->talk_rst_start, t->talk_rst_seq, t->talk_rst_ts,
                t->talk_dt_cnt ? t->talk_dt_min : 0, dt_avg, t->talk_dt_max, jitter_ms,
                t->talk_g40, t->talk_g80, t->talk_g400,
                rms, t->talk_pcm_peak, z_pct, t->talk_pcm_clip,
                t->talk_pcm_max_step, t->talk_pcm_big_step);
        fprintf(stderr,
                "[hap] talkback-ring(%s): occ(max=%u) lat(avg=%ums peak=%ums) "
                "unf=%u ovf=%u(r=%u p=%u) stale=%u(r=%u p=%u) catchup=%u "
                "sched(tlat=%ums/%u rtsp=%ums/o8=%u/g15=%u/g40=%u/y%u rxmax=%uB dec=%ums burst=%u)\n",
                reason, tp->occ_max, lat_avg, tp->lat_max_ms,
                tp->unf_count, tp->ovf_drops, tp->ovf_real, tp->ovf_plc,
                tp->stale_drops, tp->stale_real, tp->stale_plc, tp->catchup_ticks,
                tp->tlat_max_ms, tp->tlat_gt40, rs.cb_max_ms, rs.cb_over8, rs.cb_gt15,
                rs.cb_gt40, rs.cb_yields, rs.rx_buf_max,
                t->talk_dec_max_ms, t->talk_burst_max);
        if (tp->burst_recovery) {
            talk_rx *r = &t->rx;
            fprintf(stderr, "[hap] talk-rx(%s): stamp=%d samples=%u missing=%u jumps=%u "
                    "kernel_gap=%ums queue=%ums overflow=%d/%u gaps=%u(pre=%u queued=%u mixed=%u unknown=%u) "
                    "cb=%uus yields=%u beat_late=%ums train=%u joins=%u thin_plc=%u\n",
                    reason, r->enabled, r->samples, r->missing, r->jumps,
                    r->max_kernel_gap_ms, r->max_age_ms, r->overflow_enabled, r->drops,
                    r->long_gaps, r->pre_socket, r->queued, r->mixed, r->unknown,
                    r->cb_max_us, r->yields, r->beat_late_ms, r->burst_max, tp->joins, tp->thinned_plc);
            *r = (talk_rx){.enabled=r->enabled, .overflow_enabled=r->overflow_enabled,
                           .last_overflow=r->last_overflow};
        }
        t->talk_rx_pkts = 0;
        t->talk_dec_ok = 0;
        t->talk_plc_frames = 0;
        t->talk_auth_err = 0;
        t->talk_dec_err = 0;
        t->talk_tx_ok = 0;
        t->talk_tx_drop = 0;
        t->talk_silk_pkts = 0;
        t->talk_hybrid_pkts = 0;
        t->talk_celt_pkts = 0;
        t->talk_bytes = 0;
        t->talk_last_toc = 0;
        t->talk_non_apt = 0;
        t->talk_seq_gap = 0;
        t->talk_seq_ooo = 0;
        t->talk_ts_jump = 0;
        t->talk_ts_min = 0;
        t->talk_ts_max = 0;
        t->talk_ts_cnt = 0;
        t->talk_have_prev = false;
        t->talk_dt_min = 0;
        t->talk_dt_max = 0;
        t->talk_dt_sum = 0;
        t->talk_dt_cnt = 0;
        t->talk_jitter_fp = 0;
        t->talk_g40 = 0;
        t->talk_g80 = 0;
        t->talk_g400 = 0;
        t->talk_rst_start = 0;
        t->talk_rst_seq = 0;
        t->talk_rst_ts = 0;
        t->talk_dec_max_ms = 0;
        t->talk_burst_max = 0;
        t->talk_min_b = 0;
        t->talk_max_b = 0;
        t->talk_dtx_pkts = 0;
        t->talk_toc_chg = 0;
        t->talk_dec_min = 0;
        t->talk_dec_max = 0;
        t->talk_pcm_sum_sq = 0;
        t->talk_pcm_n = 0;
        t->talk_pcm_zero = 0;
        t->talk_pcm_clip = 0;
        t->talk_pcm_peak = 0;
        t->talk_pcm_max_step = 0;
        t->talk_pcm_big_step = 0;
        t->talk_pcm_have_prev = false;
        talk_pacer_reset_stats(tp);
    }
}

static bool init_opus_encoder(void) {
    if (cam.opus_enc)
        return true;
    int oerr = 0;
    // Camera mic is 8 kHz G.711 PCMU (4 kHz Nyquist). Direct 8 kHz SILK Narrowband c=0 avoids both
    // 8->24 kHz upsampling and libopus's internal 24->8 kHz resampler (-55% ARMv6 CPU, 0 SNR loss),
    // keeps TOC constant (0x08) for 60ms code-3 bundles, and decodes cleanly at 16/24 kHz per RFC 6716.
    OpusEncoder *enc = opus_encoder_create(8000, 1, OPUS_APPLICATION_VOIP, &oerr);
    if (!enc || oerr != OPUS_OK)
        return false;
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(24000));
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(0));
    opus_encoder_ctl(enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));
    opus_encoder_ctl(enc, OPUS_SET_VBR(1));
    opus_encoder_ctl(enc, OPUS_SET_BANDWIDTH(OPUS_BANDWIDTH_NARROWBAND));
    cam.opus_enc = enc;
    return true;
}

static bool any_active_talkback(HAPTime now) {
    for (int i = 0; i < 2; ++i) {
        stream_slot *s = &cam.pool.slots[i];
        if (!s->playing || !s->speaker || !s->transport)
            continue;
        cam_transport_t *t = (cam_transport_t *)s->transport;
        if (t->last_talk_ms && (now < t->last_talk_ms + (native_burst_talk ? 900 : 400) ||
                                (native_burst_talk && t->talk_pacer.count)))
            return true;
    }
    return false;
}

// Successful UDP handoff only. Remote reception and rendering require a receiver.
static void video_window(cam_transport_t *t, HAPTime now, bool final) {
    if (!native_burst_talk || !rtsp_client_enabled() || !t->window_start || now <= t->window_start)
        return;
    uint32_t elapsed = (uint32_t)(now - t->window_start);
    if (!final && elapsed < 5000) return;
    fprintf(stderr, "[hap] video-window svc=%d hint=%u ms=%u bytes=%u marker=%u "
            "kbps=%u fps_x10=%u send_fail=%u relay_loss=%u wait_idr=%u\n",
            t->svc_idx, (unsigned)t->video_max_bitrate, elapsed,
            t->window_octets, t->window_frames,
            (unsigned)((uint64_t)t->window_octets * 8 / elapsed),
            (unsigned)((uint64_t)t->window_frames * 10000 / elapsed),
            t->window_send_fail, t->window_lost, t->window_wait_idr);
    t->window_start = now;
    t->window_octets = t->window_frames = t->window_send_fail = 0;
    t->window_lost = t->window_wait_idr = 0;
}

static void release_transport(void *arg) {
    cam_transport_t *t = (cam_transport_t *)arg;
    if (!t || !t->in_use)
        return;
    talk_pace_stop(t);
    video_window(t, HAPPlatformClockGetCurrent(), true);
    talk_pacer_clear(&t->talk_pacer);
    log_talkback_stats(t, "release");
    int svc_idx = t->svc_idx;
    if (t->video_handle) {
        HAPPlatformFileHandleDeregister(t->video_handle);
        t->video_handle = 0;
    }
    if (t->audio_handle) {
        HAPPlatformFileHandleDeregister(t->audio_handle);
        t->audio_handle = 0;
    }
    if (t->video_fd >= 0) {
        close(t->video_fd);
        t->video_fd = -1;
    }
    if (t->audio_fd >= 0) {
        close(t->audio_fd);
        t->audio_fd = -1;
    }
    if (t->tx_ctx) {
        srtp_dealloc(t->tx_ctx);
        t->tx_ctx = NULL;
    }
    if (t->rx_ctx) {
        srtp_dealloc(t->rx_ctx);
        t->rx_ctx = NULL;
    }
    if (t->audio_tx_ctx) {
        srtp_dealloc(t->audio_tx_ctx);
        t->audio_tx_ctx = NULL;
    }
    if (t->audio_rx_ctx) {
        srtp_dealloc(t->audio_rx_ctx);
        t->audio_rx_ctx = NULL;
    }
    HAPRawBufferZero(t, sizeof *t);
    t->video_fd = -1;
    t->audio_fd = -1;
    cam.selected_len[svc_idx] = 0;
    if (!cam.stopping) {
        raise_streaming_status(svc_idx);
        update_frame_timer();
    }
}

static void send_rtcp_sr_common(int fd, srtp_t tx_ctx, const struct sockaddr_in *dst,
                                uint32_t ssrc, uint32_t rtp_ts, uint32_t pkt_cnt, uint32_t oct_cnt) {
    if (fd < 0 || !tx_ctx)
        return;
    uint8_t buf[28 + AUTH_SPACE];
    memset(buf, 0, sizeof buf);
    buf[0] = 0x80; // V=2, P=0, RC=0
    buf[1] = 200;  // PT=SR
    buf[2] = 0x00;
    buf[3] = 0x06; // length = 6 words (28 bytes)
    write_be32(buf + 4, ssrc);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint32_t ntp_sec = (uint32_t)((uint64_t)ts.tv_sec + 2208988800ULL);
    uint32_t ntp_frac = (uint32_t)(((uint64_t)ts.tv_nsec << 32) / 1000000000ULL);
    write_be32(buf + 8, ntp_sec);
    write_be32(buf + 12, ntp_frac);
    write_be32(buf + 16, rtp_ts);
    write_be32(buf + 20, pkt_cnt);
    write_be32(buf + 24, oct_cnt);
    int len = 28;
    if (srtp_protect_rtcp(tx_ctx, buf, &len) == srtp_err_status_ok) {
        (void)sendto(fd, buf, (size_t)len, MSG_DONTWAIT,
                     (const struct sockaddr *)dst, sizeof *dst);
    }
}

static void send_rtcp_sr(cam_transport_t *t, HAPTime now_ms) {
    if (!t->in_use)
        return;
    send_rtcp_sr_common(t->video_fd, t->tx_ctx, &t->remote_video,
                        t->local_video_ssrc, t->last_rtp_ts, t->pkt_count, t->octet_count);
    t->next_rtcp_ms = now_ms + t->rtcp_interval_ms;
}

static void send_audio_rtcp_sr(cam_transport_t *t, HAPTime now_ms) {
    if (!t->in_use)
        return;
    send_rtcp_sr_common(t->audio_fd, t->audio_tx_ctx, &t->remote_audio,
                        t->local_audio_ssrc, t->audio_ts, t->audio_pkt_count, t->audio_octet_count);
    t->next_audio_rtcp_ms = now_ms + t->audio_rtcp_interval_ms;
}

static void send_audio_opus_frame(cam_transport_t *t, const uint8_t *frame, size_t len, HAPTime now_ms) {
    if (!t->in_use || !t->audio_tx_ctx || t->audio_fd < 0 || len < 2)
        return;
    uint8_t pkt[12 + 640 + AUTH_SPACE];
    size_t pay_len = 0;

    uint32_t frame_ticks = (t->audio_sample_rate == 24000) ? 480u : 320u;
    if (t->audio_ptime == 60) {
        // Pack 3 x 20ms Opus frames into one RFC 6716 code-3 VBR packet (60ms = 960@16kHz / 1440@24kHz)
        size_t body = len - 1;
        if (body >= 252 || t->audio_pack_len + body > sizeof t->audio_pack_buf ||
            (t->audio_pack_cnt > 0 && (frame[0] & 0xfc) != (t->audio_pack_toc & 0xfc))) {
            t->audio_pack_cnt = 0;
            t->audio_pack_len = 0;
            if (body >= 252 || body > sizeof t->audio_pack_buf)
                return;
        }
        t->audio_pack_toc = frame[0];
        if (t->audio_pack_cnt < 2)
            t->audio_pack_sizes[t->audio_pack_cnt] = (uint8_t)body;
        memcpy(t->audio_pack_buf + t->audio_pack_len, frame + 1, body);
        t->audio_pack_len += body;
        if (++t->audio_pack_cnt < 3)
            return;

        pkt[12] = (uint8_t)((t->audio_pack_toc & 0xfc) | 0x03); // code 3
        pkt[13] = 0x83;                                         // VBR, 3 frames
        pkt[14] = t->audio_pack_sizes[0];
        pkt[15] = t->audio_pack_sizes[1];
        memcpy(pkt + 16, t->audio_pack_buf, t->audio_pack_len);
        pay_len = 4 + t->audio_pack_len;
        t->audio_pack_cnt = 0;
        t->audio_pack_len = 0;
        t->audio_ts += frame_ticks * 3u;
    } else {
        if (len > 640)
            return;
        memcpy(pkt + 12, frame, len);
        pay_len = len;
        t->audio_ts += frame_ticks; // 20ms @ negotiated sample rate (320@16kHz, 480@24kHz)
    }

    pkt[0] = 0x80;
    pkt[1] = (uint8_t)(t->audio_pt & 0x7f);
    pkt[2] = (uint8_t)(t->audio_seq >> 8);
    pkt[3] = (uint8_t)(t->audio_seq++);
    write_be32(pkt + 4, t->audio_ts);
    write_be32(pkt + 8, t->local_audio_ssrc);

    if (now_ms >= t->next_audio_rtcp_ms)
        send_audio_rtcp_sr(t, now_ms);

    t->audio_pkt_count++;
    t->audio_octet_count += (uint32_t)pay_len;
    int srtp_len = (int)(12 + pay_len);
    if (srtp_protect(t->audio_tx_ctx, pkt, &srtp_len) == srtp_err_status_ok) {
        (void)sendto(t->audio_fd, pkt, (size_t)srtp_len, MSG_DONTWAIT,
                     (const struct sockaddr *)&t->remote_audio, sizeof t->remote_audio);
    }
}

static uint8_t pcm16_to_ulaw(int16_t sample) {
    int sign = (sample < 0) ? 0x80 : 0;
    int mag = (sample < 0) ? -(int)sample : (int)sample;
    if (mag > 32635)
        mag = 32635;
    mag += 0x84;
    // mag is in [0x84..0x7fff]; single-cycle ARMv6 CLZ replaces bit-scan loop (bit-exact across all int16).
    int exp = (31 - __builtin_clz((unsigned)mag)) - 7;
    int mant = (mag >> (exp + 3)) & 0x0f;
    return (uint8_t)~(sign | (exp << 4) | mant);
}

static bool rtsp_talk_sink(void *context, const uint8_t *packet, size_t len) {
    (void)context;
    return rtsp_client_send_speaker(packet, len);
}

static bool talk_pace_emit(void *ctx, const uint8_t pcmu[TALK_PACER_FRAME_BYTES],
                           uint64_t now_ms, bool is_plc) {
    (void)is_plc;
    cam_transport_t *t = (cam_transport_t *)ctx;
    if (!t || !t->in_use || !t->slot || !t->slot->playing || !t->slot->speaker ||
        t->suspended || cam.speaker_mute || !rtsp_client_speaker_ready()) {
        return false;
    }
    uint8_t ch = rtsp_client_speaker_channel();
    if (talk_rtp_send(&t->talk, t->slot, t->slot->owner, now_ms, ch,
                      pcmu, TALK_PACER_FRAME_BYTES, rtsp_talk_sink, NULL)) {
        t->talk_tx_ok++;
        return true;
    }
    t->talk_tx_drop++;
    return false;
}

static void talk_pace_tick(HAPPlatformTimerRef timer, void *ctx);

static void talk_pace_arm(cam_transport_t *t, HAPTime deadline) {
    if (!t || !t->in_use || cam.stopping || t->talk_pace_timer)
        return;
    (void)HAPPlatformTimerRegister(&t->talk_pace_timer, deadline, talk_pace_tick, t);
}

static void talk_pace_tick(HAPPlatformTimerRef timer, void *ctx) {
    (void)timer;
    cam_transport_t *t = (cam_transport_t *)ctx;
    if (!t)
        return;
    t->talk_pace_timer = 0;
    if (cam.stopping || !t->in_use || !t->slot || !t->slot->playing || !t->slot->speaker ||
        t->suspended || cam.speaker_mute) {
        return;
    }
    HAPTime now = HAPPlatformClockGetCurrent();
    (void)talk_pacer_tick(&t->talk_pacer, now, talk_pace_emit, t);
    if (t->talk_pacer.next_pace_ms)
        talk_pace_arm(t, t->talk_pacer.next_pace_ms);
}

static void push_pcm8_to_pacer(cam_transport_t *t, const int16_t *pcm8, opus_int32 decoded,
                               HAPTime now, bool record_pcm_stats, bool is_plc) {
    for (opus_int32 k = 0; k < decoded; ++k) {
        int16_t s = pcm8[k];
        if (record_pcm_stats) {
            int32_t abs_s = (s < 0) ? -(int32_t)s : (int32_t)s;
            t->talk_pcm_sum_sq += (uint64_t)((int64_t)s * (int64_t)s);
            t->talk_pcm_n++;
            if (abs_s <= 16)
                t->talk_pcm_zero++;
            if (abs_s >= 32000)
                t->talk_pcm_clip++;
            if ((uint32_t)abs_s > t->talk_pcm_peak)
                t->talk_pcm_peak = (uint32_t)abs_s;
            if (t->talk_pcm_have_prev) {
                int32_t d = (int32_t)s - (int32_t)t->talk_pcm_prev;
                if (d < 0)
                    d = -d;
                if ((uint32_t)d > t->talk_pcm_max_step)
                    t->talk_pcm_max_step = (uint32_t)d;
                if (d >= 8000)
                    t->talk_pcm_big_step++;
            }
            t->talk_pcm_prev = s;
            t->talk_pcm_have_prev = true;
        }
        if (cam.speaker_volume == 0) {
            s = 0;
        } else if (cam.speaker_volume < 100) {
            s = (int16_t)(((int32_t)s * (int32_t)cam.speaker_volume) / 100);
        }
        t->talk_pcm8[t->talk_pcm8_len++] = s;
        if (t->talk_pcm8_len == TALK_FRAME_SAMPLES) {
            uint8_t pcmu[TALK_FRAME_SAMPLES];
            for (size_t j = 0; j < TALK_FRAME_SAMPLES; ++j)
                pcmu[j] = pcm16_to_ulaw(t->talk_pcm8[j]);
            t->talk_pcm8_len = 0;
            (void)talk_pacer_push(&t->talk_pacer, pcmu, now, is_plc, talk_pace_emit, t);
            HAPTime next_dl = t->talk_pacer.next_pace_ms ? t->talk_pacer.next_pace_ms : (now + 20u);
            talk_pace_arm(t, next_dl);
        }
    }
}

static void on_audio_udp_readable(HAPPlatformFileHandleRef h, HAPPlatformFileHandleEvent ev, void *ctx) {
    (void)h;
    if (!ev.isReadyForReading)
        return;
    cam_transport_t *t = (cam_transport_t *)ctx;
    if (!t || !t->in_use || t->audio_fd < 0 || !t->audio_rx_ctx || !t->slot)
        return;
    uint8_t buf[1500];
    uint32_t burst_pkts = 0;
    uint64_t start = native_burst_talk ? cam_mono_us() : 0;
    for (unsigned read_count = 0;; ++read_count) {
        // ADK select is level-triggered. Count even rejected datagrams and
        // return between decode groups so other sockets and timers can run.
        if (native_burst_talk && read_count &&
            (read_count >= TALK_RX_LIMIT || cam_mono_us() - start >= TALK_RX_BUDGET_US)) {
            t->rx.yields++;
            break;
        }
        talk_stamp stamp = {0};
        ssize_t n = native_burst_talk ? talk_recv(t->audio_fd, buf, sizeof buf, &stamp)
                                     : recvfrom(t->audio_fd, buf, sizeof buf, MSG_DONTWAIT, NULL, NULL);
        if (n <= 0)
            break;
        uint64_t dequeued = native_burst_talk ? cam_mono_us() : 0;
        if (n < 12 || (buf[0] & 0xc0) != 0x80)
            continue;
        // RFC 5761 RTCP demux: PT 192..223 (SR=200, RR=201, SDES=202, BYE=203, APP=204)
        if (buf[1] >= 192 && buf[1] <= 223) {
            if (n >= 16) {
                int len = (int)n;
                if (srtp_unprotect_rtcp(t->audio_rx_ctx, buf, &len) == srtp_err_status_ok) {
                    (void)feedback(t->slot, t->slot->owner, HAPPlatformClockGetCurrent());
                }
            }
            continue;
        }
        // Authenticated inbound SRTP talkback audio (RFC 3711 HMAC-SHA1-80 = 10-byte tag)
        if (n < 22)
            continue;
        int len = (int)n;
        if (srtp_unprotect(t->audio_rx_ctx, buf, &len) != srtp_err_status_ok) {
            t->talk_auth_err++;
            continue;
        }
        if ((buf[1] & 0x7f) != t->audio_pt) {
            t->talk_non_apt++;
            continue;
        }
        uint16_t rtp_seq = (uint16_t)(((uint16_t)buf[2] << 8) | buf[3]);
        uint32_t rtp_ts = ((uint32_t)buf[4] << 24) | ((uint32_t)buf[5] << 16) |
                          ((uint32_t)buf[6] << 8) | buf[7];
        size_t off = 12 + (size_t)(buf[0] & 0x0f) * 4;
        if (off > (size_t)len)
            continue;
        if (buf[0] & 0x10) {
            if (off + 4 > (size_t)len)
                continue;
            uint16_t ext_words = (uint16_t)(((uint16_t)buf[off + 2] << 8) | buf[off + 3]);
            off += 4 + (size_t)ext_words * 4;
            if (off > (size_t)len)
                continue;
        }
        size_t rtp_end = (size_t)len;
        if (buf[0] & 0x20) {
            if (rtp_end == 0)
                continue;
            uint8_t pad = buf[rtp_end - 1];
            if (pad == 0 || pad > rtp_end - off)
                continue;
            rtp_end -= pad;
        }
        if (off >= rtp_end)
            continue;
        if (t->suspended || !t->slot->playing || cam.speaker_mute || !cam.opus_dec ||
            !rtsp_client_speaker_ready())
            continue;

        HAPTime now = HAPPlatformClockGetCurrent();
        if (!t->slot->speaker) {
            // Release stale speaker grant (>1000 ms idle) from another slot before acquiring.
            for (int i = 0; i < 2; ++i) {
                stream_slot *other = &cam.pool.slots[i];
                if (other != t->slot && other->playing && other->speaker && other->transport) {
                    cam_transport_t *ot = (cam_transport_t *)other->transport;
                    if (now >= ot->last_talk_ms + 1000) {
                        talk_pace_stop(ot);
                        talk_pacer_clear(&ot->talk_pacer);
                        log_talkback_stats(ot, "idle");
                        (void)talk(&cam.pool, other->owner, other->id, false);
                        ot->talk.start = true;
                        ot->talk_pcm8_len = 0;
                        ot->talk_have_prev = false;
                    }
                }
            }
            if (!talk(&cam.pool, t->slot->owner, t->slot->id, true))
                continue;
        }

        // Classify RTP continuity strictly by RTP seq/ts (NEVER reset Opus on wall-clock jitter alone).
        talk_rtp_decision_t rd = talk_rtp_classify(t->talk_have_prev, t->talk_prev_seq, t->talk_prev_ts,
                                                   rtp_seq, rtp_ts, t->audio_sample_rate, t->audio_ptime);
        if (rd.action == TALK_RTP_LATE_OOO) {
            t->talk_seq_ooo++;
            continue;
        }

        burst_pkts++;
        if (t->talk_rx_pkts > 0) {
            uint32_t dt = (now >= t->last_talk_ms) ? (uint32_t)(now - t->last_talk_ms) : 0;
            if (t->talk_dt_cnt == 0 || dt < t->talk_dt_min)
                t->talk_dt_min = dt;
            if (dt > t->talk_dt_max)
                t->talk_dt_max = dt;
            t->talk_dt_sum += dt;
            t->talk_dt_cnt++;
            int32_t d_ms = (int32_t)dt - (int32_t)t->audio_ptime;
            if (d_ms < 0)
                d_ms = -d_ms;
            t->talk_jitter_fp += (uint32_t)d_ms - ((t->talk_jitter_fp + 8u) >> 4);
            if (dt > 40)
                t->talk_g40++;
            if (dt > 80)
                t->talk_g80++;
            if (dt >= 400)
                t->talk_g400++;
        }
        t->last_talk_ms = now;
        if (native_burst_talk) {
            talk_observe(&t->rx, stamp, dequeued);
            if (!t->beat_timer) talk_beat(0, t);
        }

        if (t->talk_have_prev) {
            if (t->talk_ts_cnt == 0 || rd.tdiff < t->talk_ts_min)
                t->talk_ts_min = rd.tdiff;
            if (rd.tdiff > t->talk_ts_max)
                t->talk_ts_max = rd.tdiff;
            t->talk_ts_cnt++;
            if (rd.ts_unexpected)
                t->talk_ts_jump++;
            t->talk_seq_gap += rd.lost_pkts;
        }
        t->talk_prev_seq = rtp_seq;
        t->talk_prev_ts = rtp_ts;
        t->talk_have_prev = true;

        if (rd.action == TALK_RTP_START || rd.action == TALK_RTP_RESET_SEQ || rd.action == TALK_RTP_RESET_TS) {
            if (rd.action == TALK_RTP_START)
                t->talk_rst_start++;
            else if (rd.action == TALK_RTP_RESET_SEQ)
                t->talk_rst_seq++;
            else
                t->talk_rst_ts++;
            t->talk.start = true;
            t->talk_pcm8_len = 0;
            opus_decoder_ctl(cam.opus_dec, OPUS_RESET_STATE);
        } else if (rd.action == TALK_RTP_LOSS && rd.plc_frames > 0) {
            // Small packet loss: run stock libopus PLC to preserve continuous decoder state.
            opus_int32 plc_len = (opus_int32)(t->talk_last_dec_samples ? t->talk_last_dec_samples : TALK_FRAME_SAMPLES);
            if (plc_len > 960)
                plc_len = 960;
            for (uint32_t p = 0; p < rd.plc_frames; ++p) {
                int16_t plc_pcm[960];
                opus_int32 pd = opus_decode(cam.opus_dec, NULL, 0, plc_pcm, plc_len, 0);
                if (pd > 0) {
                    t->talk_plc_frames++;
                    push_pcm8_to_pacer(t, plc_pcm, pd, now, false, true);
                }
            }
        }

        size_t pay_len = rtp_end - off;
        uint8_t toc = buf[off];
        uint8_t cfg = toc >> 3;
        if (t->talk_rx_pkts > 0 && toc != t->talk_last_toc)
            t->talk_toc_chg++;
        if (t->talk_rx_pkts == 0 || (uint32_t)pay_len < t->talk_min_b)
            t->talk_min_b = (uint32_t)pay_len;
        if ((uint32_t)pay_len > t->talk_max_b)
            t->talk_max_b = (uint32_t)pay_len;
        if (pay_len <= 3)
            t->talk_dtx_pkts++;
        t->talk_rx_pkts++;
        t->talk_last_toc = toc;
        t->talk_bytes += (uint32_t)pay_len;
        if (cfg < 12)
            t->talk_silk_pkts++;
        else if (cfg < 16)
            t->talk_hybrid_pkts++;
        else
            t->talk_celt_pkts++;

        int16_t pcm8[960];
        HAPTime dec_t0 = HAPPlatformClockGetCurrent();
        opus_int32 decoded = opus_decode(cam.opus_dec, buf + off, (opus_int32)pay_len,
                                         pcm8, 960, 0);
        HAPTime dec_t1 = HAPPlatformClockGetCurrent();
        uint32_t dec_ms = (dec_t1 >= dec_t0) ? (uint32_t)(dec_t1 - dec_t0) : 0u;
        if (dec_ms > t->talk_dec_max_ms)
            t->talk_dec_max_ms = dec_ms;
        if (decoded <= 0) {
            t->talk_dec_err++;
            continue;
        }
        t->talk_dec_ok++;
        t->talk_last_dec_samples = (uint32_t)decoded;
        if (t->talk_dec_min == 0 || (uint32_t)decoded < t->talk_dec_min)
            t->talk_dec_min = (uint32_t)decoded;
        if ((uint32_t)decoded > t->talk_dec_max)
            t->talk_dec_max = (uint32_t)decoded;
        push_pcm8_to_pacer(t, pcm8, decoded, now, true, false);
    }
    if (burst_pkts > t->talk_burst_max)
        t->talk_burst_max = burst_pkts;
    if (burst_pkts > 0)
        talk_pacer_clamp_stale(&t->talk_pacer);
    if (native_burst_talk) {
        uint32_t elapsed = (uint32_t)(cam_mono_us() - start);
        if (elapsed > t->rx.cb_max_us) t->rx.cb_max_us = elapsed;
    }
}

static bool srtp_video_out(void *arg, uint8_t *buf, size_t len) {
    cam_transport_t *t = (cam_transport_t *)arg;
    if (!t || !t->in_use || !t->tx_ctx || t->video_fd < 0 || len < 12)
        return false;
    bool marker = (buf[1] & 128) != 0;
    uint32_t ts = ((uint32_t)buf[4] << 24) | ((uint32_t)buf[5] << 16) |
                     ((uint32_t)buf[6] << 8) | buf[7];
    int srtp_len = (int)len;
    if (srtp_protect(t->tx_ctx, buf, &srtp_len) != srtp_err_status_ok) {
        t->window_send_fail++;
        return false;
    }
    ssize_t sent = sendto(t->video_fd, buf, (size_t)srtp_len, MSG_DONTWAIT,
                          (const struct sockaddr *)&t->remote_video, sizeof t->remote_video);
    if (sent != srtp_len) {
        t->window_send_fail++;
        return false; // an unsent fragment invalidates this AU, resync at IDR
    }
    t->pkt_count++;
    t->octet_count += (uint32_t)(len - 12);
    t->last_rtp_ts = ts;
    t->window_octets += (uint32_t)(len - 12);
    t->window_frames += marker;
    return true;
}

static void on_video_udp_readable(HAPPlatformFileHandleRef h, HAPPlatformFileHandleEvent ev, void *ctx) {
    (void)h;
    if (!ev.isReadyForReading)
        return;
    cam_transport_t *t = (cam_transport_t *)ctx;
    if (!t || !t->in_use || t->video_fd < 0 || !t->rx_ctx || !t->slot)
        return;
    uint8_t buf[1500];
    for (;;) {
        ssize_t n = recvfrom(t->video_fd, buf, sizeof buf, MSG_DONTWAIT, NULL, NULL);
        if (n <= 0)
            break;
        // RFC 5761 RTCP demux: PT 192..223 (SR=200, RR=201, SDES=202, BYE=203, APP=204)
        if (n >= 16 && (buf[0] & 0xc0) == 0x80 && buf[1] >= 192 && buf[1] <= 223) {
            int len = (int)n;
            if (srtp_unprotect_rtcp(t->rx_ctx, buf, &len) == srtp_err_status_ok) {
                (void)feedback(t->slot, t->slot->owner, HAPPlatformClockGetCurrent());
            }
        }
    }
}

// ---- Synthetic H.264 Producer -> homekit/media/relay.c -> libsrtp ----

static void feed_nal_to_relay(const uint8_t *nal, size_t n, uint32_t ts, bool last_in_au) {
    const size_t max_payload = 1200;
    uint8_t pkt[PACKET_LIMIT];
    pkt[0] = 0x80;
    write_be32(pkt + 4, ts);
    write_be32(pkt + 8, 0x4E455354u); // synthetic source SSRC

    if (n <= max_payload) {
        pkt[1] = (uint8_t)(96 | (last_in_au ? 128 : 0));
        pkt[2] = (uint8_t)(cam.src_seq >> 8);
        pkt[3] = (uint8_t)(cam.src_seq++);
        memcpy(pkt + 12, nal, n);
        (void)relay_feed(&cam.video_src, pkt, 12 + n);
        return;
    }

    // Fragment into FU-A packets (exact format expected by relay_feed)
    uint8_t hdr = nal[0];
    const uint8_t *p = nal + 1;
    size_t rem = n - 1;
    bool first = true;
    while (rem > 0) {
        size_t chunk = rem > max_payload - 2 ? max_payload - 2 : rem;
        bool last = (rem == chunk);
        pkt[1] = (uint8_t)(96 | ((last && last_in_au) ? 128 : 0));
        pkt[2] = (uint8_t)(cam.src_seq >> 8);
        pkt[3] = (uint8_t)(cam.src_seq++);
        pkt[12] = (uint8_t)((hdr & 0xe0) | 28);
        pkt[13] = (uint8_t)((hdr & 0x1f) | (first ? 0x80 : 0) | (last ? 0x40 : 0));
        memcpy(pkt + 14, p, chunk);
        (void)relay_feed(&cam.video_src, pkt, 14 + chunk);
        p += chunk;
        rem -= chunk;
        first = false;
    }
}

static bool any_active_stream(void) {
    for (int i = 0; i < 2; ++i) {
        if (cam.pool.slots[i].playing)
            return true;
    }
    return false;
}

static void frame_tick(HAPPlatformTimerRef timer, void *ctx) {
    (void)timer;
    (void)ctx;
    cam.frame_timer = 0;
    if (cam.stopping || !any_active_stream())
        return;

    // Advance one access unit (all NALs up to is_last_in_au == 1) through relay_feed.
    HAPTime now = HAPPlatformClockGetCurrent();
    if (cam.nal_cursor >= CAM_H264_NAL_COUNT)
        cam.nal_cursor = 0;
    bool emitted = false;
    while (cam.nal_cursor < CAM_H264_NAL_COUNT) {
        const cam_nal_t *nal = &cam_h264_nals[cam.nal_cursor++];
        bool last = nal->is_last_in_au != 0;
        feed_nal_to_relay(cam_h264_data + nal->offset, nal->length, cam.src_ts, last);
        if (last) {
            emitted = true;
            break;
        }
    }
    if (cam.nal_cursor >= CAM_H264_NAL_COUNT)
        cam.nal_cursor = 0;
    cam.src_ts += 3000; // 30 fps @ 90 kHz RTP clock

    if (emitted) {
        for (int i = 0; i < 2; ++i) {
            stream_slot *s = &cam.pool.slots[i];
            if (!s->playing || !s->transport)
                continue;
            cam_transport_t *t = (cam_transport_t *)s->transport;
            if (t->suspended)
                continue;
            if (now >= t->next_rtcp_ms)
                send_rtcp_sr(t, now);
            (void)relay_emit(&cam.video_src, &s->video, srtp_video_out, t);
        }
    }

    if (!cam.stopping && any_active_stream()) {
        (void)HAPPlatformTimerRegister(&cam.frame_timer, now + 33, frame_tick, NULL);
    }
}

static void audio_tick(HAPPlatformTimerRef timer, void *ctx) {
    (void)timer;
    (void)ctx;
    cam.audio_timer = 0;
    if (cam.stopping || !any_active_stream())
        return;

    HAPTime now = HAPPlatformClockGetCurrent();
    if (cam.opus_cursor >= CAM_OPUS_FRAME_COUNT)
        cam.opus_cursor = 0;
    const cam_opus_t *of = &cam_opus_frames[cam.opus_cursor++];
    if (cam.opus_cursor >= CAM_OPUS_FRAME_COUNT)
        cam.opus_cursor = 0;

    if (!cam.mic_mute) {
        for (int i = 0; i < 2; ++i) {
            stream_slot *s = &cam.pool.slots[i];
            if (!s->playing || !s->transport)
                continue;
            cam_transport_t *t = (cam_transport_t *)s->transport;
            if (t->suspended)
                continue;
            send_audio_opus_frame(t, cam_opus_data + of->offset, of->length, now);
        }
    }

    if (!cam.stopping && any_active_stream()) {
        (void)HAPPlatformTimerRegister(&cam.audio_timer, now + 20, audio_tick, NULL);
    }
}

// ---- G.711 mu-law (8 kHz) -> 8 kHz SILK Narrowband Opus + RTSP callbacks ----

static int16_t ulaw_to_pcm16_init(uint8_t u) {
    u = (uint8_t)~u;
    int t = ((u & 0x0f) << 3) + 0x84;
    t <<= ((u & 0x70) >> 4);
    return (int16_t)((u & 0x80) ? (0x84 - t) : (t - 0x84));
}

static uint64_t cam_mono_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
    return (uint64_t)HAPPlatformClockGetCurrent() * 1000ull;
}

static bool cam_video_has_pending(void *ctx) {
    (void)ctx;
    for (int i = 0; i < 2; ++i) {
        stream_slot *s = &cam.pool.slots[i];
        if (!s->playing || !s->transport)
            continue;
        cam_transport_t *t = (cam_transport_t *)s->transport;
        if (!t->suspended && t->video_cur.active)
            return true;
    }
    return false;
}

static unsigned cam_video_drain_step(unsigned max_pkts, uint64_t deadline_us, void *ctx) {
    (void)ctx;
    if (max_pkts == 0) {
        // Explicit abort/reset on RTSP disconnect or stop: clear half-emitted AU cursors.
        for (int i = 0; i < 2; ++i) {
            stream_slot *s = &cam.pool.slots[i];
            if (s->transport) {
                cam_transport_t *t = (cam_transport_t *)s->transport;
                if (t->video_cur.active) {
                    t->video_cur.active = false;
                    s->video.synced = false;
                }
            }
        }
        return 0;
    }
    if (cam.stopping)
        return 0;
    unsigned total = 0;
    for (int i = 0; i < 2 && total < max_pkts; ++i) {
        stream_slot *s = &cam.pool.slots[i];
        if (!s->playing || !s->transport)
            continue;
        cam_transport_t *t = (cam_transport_t *)s->transport;
        if (t->suspended || !t->video_cur.active)
            continue;
        while (t->video_cur.active && total < max_pkts) {
            if (total > 0 && deadline_us > 0 && cam_mono_us() >= deadline_us)
                return total;
            unsigned emitted = 0;
            int r = relay_emit_step(&cam.video_src, &s->video, &t->video_cur,
                                    srtp_video_out, t, 1u, &emitted);
            total += emitted;
            if (r != 0)
                break;
        }
    }
    return total;
}

typedef struct {
    const uint8_t *buf;
    size_t bits, pos;
} sps_bits_t;

static bool sps_read_u(sps_bits_t *b, unsigned n, uint32_t *out) {
    if (n > 32 || b->pos + n > b->bits) return false;
    uint32_t v = 0;
    for (unsigned i = 0; i < n; ++i) {
        size_t p = b->pos++;
        v = (v << 1) | ((b->buf[p >> 3] >> (7u - (p & 7u))) & 1u);
    }
    *out = v;
    return true;
}

static bool sps_read_ue(sps_bits_t *b, uint32_t *out) {
    unsigned zeros = 0;
    uint32_t bit = 0;
    while (zeros < 31) {
        if (!sps_read_u(b, 1, &bit)) return false;
        if (bit) break;
        zeros++;
    }
    if (zeros >= 31) return false;
    uint32_t suffix = 0;
    if (zeros && !sps_read_u(b, zeros, &suffix)) return false;
    *out = ((1u << zeros) - 1u) + suffix;
    return true;
}

static bool sps_skip_scaling_list(sps_bits_t *b, unsigned size) {
    int last = 8, next = 8;
    for (unsigned j = 0; j < size; ++j) {
        if (next != 0) {
            uint32_t code = 0;
            if (!sps_read_ue(b, &code)) return false;
            int32_t delta = (code & 1u) ? (int32_t)((code + 1u) >> 1) : -(int32_t)(code >> 1);
            next = (last + delta + 256) & 255;
        }
        last = (next == 0) ? last : next;
    }
    return true;
}

// Parse H.264 SPS RBSP (ISO/IEC 14496-10 7.3.2.1.1) to log actual encoded dimensions.
static bool parse_h264_sps_dims(const uint8_t *nal, size_t len, uint32_t *out_w, uint32_t *out_h) {
    if (!nal || len < 5 || (nal[0] & 31u) != 7u) return false;
    uint8_t rbsp[256];
    size_t rlen = 0;
    for (size_t i = 1; i < len && rlen < sizeof rbsp; ++i) {
        if (i >= 3 && nal[i - 2] == 0 && nal[i - 1] == 0 && nal[i] == 3)
            continue;
        rbsp[rlen++] = nal[i];
    }
    sps_bits_t b = { .buf = rbsp, .bits = rlen * 8u, .pos = 0 };
    uint32_t profile = 0, dummy = 0, chroma = 1, poc = 0, sep = 0;
    if (!sps_read_u(&b, 8, &profile) || !sps_read_u(&b, 16, &dummy) || !sps_read_ue(&b, &dummy))
        return false;
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 ||
        profile == 44 || profile == 83 || profile == 86 || profile == 118 ||
        profile == 128 || profile == 138 || profile == 139 || profile == 134) {
        if (!sps_read_ue(&b, &chroma)) return false;
        if (chroma == 3 && !sps_read_u(&b, 1, &sep)) return false;
        if (!sps_read_ue(&b, &dummy) || !sps_read_ue(&b, &dummy) || !sps_read_u(&b, 1, &dummy))
            return false;
        uint32_t has_sm = 0;
        if (!sps_read_u(&b, 1, &has_sm)) return false;
        if (has_sm) {
            unsigned nlists = (chroma != 3) ? 8u : 12u;
            for (unsigned i = 0; i < nlists; ++i) {
                uint32_t pres = 0;
                if (!sps_read_u(&b, 1, &pres)) return false;
                if (pres && !sps_skip_scaling_list(&b, i < 6u ? 16u : 64u)) return false;
            }
        }
    }
    if (!sps_read_ue(&b, &dummy) || !sps_read_ue(&b, &poc)) return false;
    if (poc == 0) {
        if (!sps_read_ue(&b, &dummy)) return false;
    } else if (poc == 1) {
        uint32_t nref = 0;
        if (!sps_read_u(&b, 1, &dummy) || !sps_read_ue(&b, &dummy) ||
            !sps_read_ue(&b, &dummy) || !sps_read_ue(&b, &nref) || nref > 255u)
            return false;
        for (uint32_t i = 0; i < nref; ++i)
            if (!sps_read_ue(&b, &dummy)) return false;
    }
    uint32_t mbs_w = 0, mbs_h = 0, frame_mbs = 0, crop = 0;
    if (!sps_read_ue(&b, &dummy) || !sps_read_u(&b, 1, &dummy) ||
        !sps_read_ue(&b, &mbs_w) || !sps_read_ue(&b, &mbs_h) ||
        !sps_read_u(&b, 1, &frame_mbs))
        return false;
    if (!frame_mbs && !sps_read_u(&b, 1, &dummy)) return false;
    if (!sps_read_u(&b, 1, &dummy) || !sps_read_u(&b, 1, &crop)) return false;
    uint32_t cl = 0, cr = 0, ct = 0, cb = 0;
    if (crop) {
        if (!sps_read_ue(&b, &cl) || !sps_read_ue(&b, &cr) ||
            !sps_read_ue(&b, &ct) || !sps_read_ue(&b, &cb))
            return false;
    }
    uint32_t unit_x = (chroma == 1 || chroma == 2) ? 2u : 1u;
    uint32_t unit_y = ((chroma == 1) ? 2u : 1u) * (2u - frame_mbs);
    if (sep) { unit_x = 1u; unit_y = 2u - frame_mbs; }
    uint32_t w = (mbs_w + 1u) * 16u;
    uint32_t h = (2u - frame_mbs) * (mbs_h + 1u) * 16u;
    if (unit_x * (cl + cr) >= w || unit_y * (ct + cb) >= h) return false;
    *out_w = w - unit_x * (cl + cr);
    *out_h = h - unit_y * (ct + cb);
    return true;
}

static void on_rtsp_video_rtp(const uint8_t *rtp, size_t len, void *ctx) {
    (void)ctx;
    if (cam.stopping || !any_active_stream())
        return;
    relay_result result = relay_feed(&cam.video_src, rtp, len);
    if (result == MORE)
        return;
    HAPTime now = HAPPlatformClockGetCurrent();
    for (int i = 0; i < 2; ++i) {
        stream_slot *s = &cam.pool.slots[i];
        if (!s->playing || !s->transport)
            continue;
        cam_transport_t *t = (cam_transport_t *)s->transport;
        if (t->suspended)
            continue;
        if (result == LOST) {
            t->window_lost++;
            continue;
        }
        if (!t->sps_logged && cam.video_src.nsps > 0) {
            uint32_t sw = 0, sh = 0;
            if (parse_h264_sps_dims(cam.video_src.sps, cam.video_src.nsps, &sw, &sh)) {
                t->sps_logged = true;
                fprintf(stderr, "[hap] video-sps svc=%d sps=%ux%u requested=%ux%u mode=%s\n",
                        t->svc_idx, sw, sh, (unsigned)t->req_width, (unsigned)t->req_height,
                        hk_vmode_name(t->video_mode));
            }
        }
        if (now >= t->next_rtcp_ms)
            send_rtcp_sr(t, now);
        if (!relay_emit_begin(&cam.video_src, &s->video, &t->video_cur))
            t->window_wait_idr++;
    }
}

static void on_rtsp_audio_rtp(const uint8_t *rtp, size_t len, void *ctx) {
    (void)ctx;
    if (cam.stopping || !cam.opus_enc || !any_active_stream() || len <= 12)
        return;
    if ((rtp[0] & 0xc0) != 0x80 || (rtp[1] & 0x7f) != 0) // PT 0 = PCMU/8000
        return;
    size_t csrc_bytes = (size_t)(rtp[0] & 0x0f) * 4;
    if (12 + csrc_bytes >= len)
        return;
    HAPTime now = HAPPlatformClockGetCurrent();
    if (cam.mic_mute || (native_half_duplex_talk && any_active_talkback(now))) {
        cam.pcm8_len = 0;
        // A partial 60 ms packet must never carry pre-mute speech after resume.
        for (int i = 0; i < 2; ++i) {
            cam.transports[i].audio_pack_cnt = 0;
            cam.transports[i].audio_pack_len = 0;
        }
        return;
    }
    const uint8_t *src = rtp + 12 + csrc_bytes;
    size_t n = len - (12 + csrc_bytes);

    for (size_t k = 0; k < n; ++k) {
        int16_t sample = cam.ulaw_lut[src[k]];
        if (cam.mic_volume == 0)
            sample = 0;
        else if (cam.mic_volume < 100)
            sample = (int16_t)(((int32_t)sample * (int32_t)cam.mic_volume) / 100);
        cam.pcm8_buf[cam.pcm8_len++] = sample;
        if (cam.pcm8_len == 160) {
            uint8_t opus_pkt[250];
            cam.pcm8_len = 0;
            opus_int32 encoded = opus_encode(cam.opus_enc, cam.pcm8_buf, 160,
                                             opus_pkt, (opus_int32)sizeof opus_pkt);
            if (encoded >= 2) {
                for (int i = 0; i < 2; ++i) {
                    stream_slot *s = &cam.pool.slots[i];
                    if (!s->playing || !s->transport)
                        continue;
                    cam_transport_t *t = (cam_transport_t *)s->transport;
                    if (!t->suspended)
                        send_audio_opus_frame(t, opus_pkt, (size_t)encoded, now);
                }
            }
        }
    }
}

static void update_frame_timer(void) {
    if (rtsp_client_enabled()) {
        if (any_active_stream()) {
            uint32_t max_vbr = 0;
            hk_video_mode_t best_mode = HK_VMODE_NONE;
            for (int i = 0; i < 2; ++i) {
                stream_slot *s = &cam.pool.slots[i];
                if (s->playing && s->transport) {
                    cam_transport_t *t = (cam_transport_t *)s->transport;
                    if (!t->suspended) {
                        if (t->video_max_bitrate > max_vbr)
                            max_vbr = t->video_max_bitrate;
                        if (t->video_mode > best_mode)
                            best_mode = t->video_mode;
                    }
                }
            }
            rtsp_client_set_video_hint(max_vbr,
                                       best_mode != HK_VMODE_NONE ? hk_vmode_name(best_mode) : NULL);
            if (!cam.video_src.initialized)
                memset(&cam.video_src, 0, sizeof cam.video_src);
            rtsp_client_start();
        } else {
            rtsp_client_set_video_hint(0, NULL);
            rtsp_client_stop();
            for (int i = 0; i < 2; ++i)
                cam.transports[i].video_cur.active = false;
            memset(&cam.video_src, 0, sizeof cam.video_src);
            cam.pcm8_len = 0;
        }
        return;
    }
    if (any_active_stream()) {
        HAPTime now = HAPPlatformClockGetCurrent();
        if (!cam.frame_timer) {
            // Reset producer to AU 0 (SPS+PPS+IDR) when transitioning 0 -> 1 active stream.
            memset(&cam.video_src, 0, sizeof cam.video_src);
            cam.nal_cursor = 0;
            cam.src_seq = 1;
            (void)HAPPlatformTimerRegister(&cam.frame_timer, now + 5, frame_tick, NULL);
        }
        if (!cam.audio_timer) {
            cam.opus_cursor = 0;
            (void)HAPPlatformTimerRegister(&cam.audio_timer, now + 10, audio_tick, NULL);
        }
    } else {
        if (cam.frame_timer) {
            HAPPlatformTimerDeregister(cam.frame_timer);
            cam.frame_timer = 0;
        }
        if (cam.audio_timer) {
            HAPPlatformTimerDeregister(cam.audio_timer);
            cam.audio_timer = 0;
        }
    }
}

static void motion_tick(HAPPlatformTimerRef timer, void *ctx) {
    (void)timer;
    (void)ctx;
    cam.motion_timer = 0;
    if (cam.stopping || !native_motion_file)
        return;
    HAPTime now = HAPPlatformClockGetCurrent();

    // Optionally monitor /tmp/night_vision.status for day<->night IR transition suppression.
    if (native_nv_status_file) {
        int nfd = open(native_nv_status_file, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
        if (nfd >= 0) {
            char nvbuf[256];
            ssize_t nn = read(nfd, nvbuf, sizeof nvbuf);
            close(nfd);
            bool is_night = false;
            if (nn > 0 && motion_parse_nv_status(nvbuf, (size_t)nn, &is_night))
                motion_filter_observe_nv(&cam.motion_filter, true, is_night, (uint64_t)now);
        }
    }

    bool valid = false;
    bool active = false;
    int fd = open(native_motion_file, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd >= 0) {
        char buf[64];
        ssize_t n = read(fd, buf, sizeof buf);
        close(fd);
        if (n > 0 && motion_parse(buf, (size_t)n, &active))
            valid = true;
    }

    motion_filter_step_t st = motion_filter_step(&cam.motion_filter, valid, active, (uint64_t)now);
    if (st.motion_changed) {
        fprintf(stderr, "[hap] motion detected=%d raw=%d trig=%u cool=%u ir=%u stale=%u\n",
                cam.motion_filter.reported_active ? 1 : 0,
                cam.motion_filter.raw_active ? 1 : 0,
                cam.motion_filter.triggers,
                cam.motion_filter.suppressed_cooldown,
                cam.motion_filter.suppressed_ir,
                cam.motion_filter.cleared_stale);
        if (cam.server) {
            HAPAccessoryServerRaiseEvent(cam.server, (const HAPCharacteristic *)&motionDetectedChar,
                                         &motionSensorService, &cameraAccessory);
        }
    }
    if (st.active_changed && cam.server) {
        HAPAccessoryServerRaiseEvent(cam.server, (const HAPCharacteristic *)&motionStatusActiveChar,
                                     &motionSensorService, &cameraAccessory);
    }
    if (st.fault_changed) {
        fprintf(stderr, "[hap] motion sensor_active=%d fault=%d\n",
                cam.motion_filter.sensor_active ? 1 : 0,
                cam.motion_filter.sensor_fault ? 1 : 0);
        if (cam.server) {
            HAPAccessoryServerRaiseEvent(cam.server, (const HAPCharacteristic *)&motionStatusFaultChar,
                                         &motionSensorService, &cameraAccessory);
        }
    }
    (void)HAPPlatformTimerRegister(&cam.motion_timer, now + 250, motion_tick, NULL);
}

static unsigned count_active_streams(void) {
    unsigned n = 0;
    for (int i = 0; i < 2; ++i)
        if (cam.pool.slots[i].playing) n++;
    return n;
}

static void shed_homekit_streams(bool all, const char *reason) {
    bool dropped_any = false;
    if (all) {
        for (int i = 0; i < 2; ++i) {
            if (cam.pool.slots[i].owner) {
                stream_slot *s = &cam.pool.slots[i];
                uint64_t owner = s->owner;
                uint8_t sid[16];
                memcpy(sid, s->id, 16);
                if (end_stream(&cam.pool, owner, sid))
                    dropped_any = true;
            }
            if (cam.pending[i].valid)
                clear_pending(i);
        }
    } else if (count_active_streams() >= 2) {
        // Shed the secondary stream (prefer svc_idx == 1, else slot 1) while preserving primary stream.
        int victim = -1;
        for (int i = 1; i >= 0; --i) {
            stream_slot *s = &cam.pool.slots[i];
            if (s->playing && s->transport && ((cam_transport_t *)s->transport)->svc_idx == 1) {
                victim = i;
                break;
            }
        }
        if (victim < 0 && cam.pool.slots[1].playing)
            victim = 1;
        if (victim >= 0) {
            stream_slot *s = &cam.pool.slots[victim];
            uint64_t owner = s->owner;
            uint8_t sid[16];
            memcpy(sid, s->id, 16);
            if (end_stream(&cam.pool, owner, sid))
                dropped_any = true;
        }
    }
    if (dropped_any) {
        update_frame_timer();
        fprintf(stderr, "[hap] resource-guard shed=%s reason=%s cpu=%u%% memfree=%ukB rss=%ukB dvr_txq=%uB\n",
                all ? "all" : "secondary", reason ? reason : "pressure",
                cam.rg.last_cpu_pct, cam.rg.last_mem_free_kb, cam.rg.last_hap_rss_kb,
                cam.rg.last_dvr_txq_b);
    }
}

static void sweep_tick(HAPPlatformTimerRef timer, void *ctx) {
    (void)timer;
    (void)ctx;
    cam.sweep_timer = 0;
    if (cam.stopping)
        return;
    HAPTime now = HAPPlatformClockGetCurrent();
    sweep(&cam.pool, 0, now);
    for (int i = 0; i < 2; i++)
        if (cam.transports[i].in_use) video_window(&cam.transports[i], now, false);
    // Release idle speaker grant after 1000 ms without inbound talkback packets
    for (int i = 0; i < 2; ++i) {
        stream_slot *s = &cam.pool.slots[i];
        if (s->playing && s->speaker && s->transport) {
            cam_transport_t *t = (cam_transport_t *)s->transport;
            if (now >= t->last_talk_ms + 1000 && t->talk_pacer.count == 0) {
                talk_pace_stop(t);
                talk_pacer_clear(&t->talk_pacer);
                log_talkback_stats(t, "idle");
                (void)talk(&cam.pool, s->owner, s->id, false);
                t->talk.start = true;
                t->talk_pcm8_len = 0;
                t->talk_have_prev = false;
            }
        }
    }
    // Clean up pending setups whose reservation timed out
    for (int i = 0; i < 2; ++i) {
        if (cam.pending[i].valid && cam.pending[i].slot && !cam.pending[i].slot->owner) {
            clear_pending(i);
            raise_streaming_status(i);
        }
    }
    // Optional DVR/system resource protection guard (sheds HomeKit streams before hard limits)
    if (cam.rg.enabled) {
        rg_decision_t rgd = resource_guard_tick(&cam.rg, (uint64_t)now);
        if (rgd.sampled && rgd.level_changed) {
            bool prev_all = cam.rg_shed_all;
            cam.rg_shed_all = (rgd.level == RG_LEVEL_SHED_ALL);
            cam.rg_shed_secondary = (rgd.level >= RG_LEVEL_SHED_SECONDARY);
            fprintf(stderr, "[hap] resource-guard level=%d reason=%s cpu=%u%% memfree=%ukB rss=%ukB dvr_txq=%uB\n",
                    (int)rgd.level, rgd.reason ? rgd.reason : "ok",
                    cam.rg.last_cpu_pct, cam.rg.last_mem_free_kb, cam.rg.last_hap_rss_kb,
                    cam.rg.last_dvr_txq_b);
            if (rgd.level == RG_LEVEL_SHED_ALL) {
                shed_homekit_streams(true, rgd.reason);
                raise_streaming_status(0);
                raise_streaming_status(1);
            } else if (rgd.level == RG_LEVEL_SHED_SECONDARY) {
                shed_homekit_streams(false, rgd.reason);
                if (prev_all) {
                    raise_streaming_status(0);
                    raise_streaming_status(1);
                }
            } else if (prev_all) {
                raise_streaming_status(0);
                raise_streaming_status(1);
            }
        }
    }
    uint32_t sweep_step = 1000u;
    if (cam.rg.enabled && cam.rg.cfg.sample_interval_ms > 0 && cam.rg.cfg.sample_interval_ms < sweep_step)
        sweep_step = cam.rg.cfg.sample_interval_ms;
    (void)HAPPlatformTimerRegister(&cam.sweep_timer, now + sweep_step, sweep_tick, NULL);
}

// ---- POST /resource JPEG snapshot handler (called only on verified encrypted HAP sessions) ----

static bool find_json_image_request(const char *body, size_t len) {
    if (!body || len < 10 || len > 1024)
        return false;
    // Copy to NUL-terminated stack buffer for safe substring check.
    char tmp[1025];
    memcpy(tmp, body, len);
    tmp[len] = '\0';
    return strstr(tmp, "\"resource-type\"") != NULL && strstr(tmp, "\"image\"") != NULL;
}

bool native_resource_is_image_request(const char *reqBody, size_t reqLen) {
    return find_json_image_request(reqBody, reqLen);
}

bool native_resource_is_live(void) {
    return snapshot_client_enabled();
}

void native_resource_get_synthetic_jpeg(const uint8_t **data, size_t *len) {
    *data = cam_jpeg_data;
    *len = CAM_JPEG_LEN;
}

// ---- TLV8 helpers ----

static HAPError append_tlv(HAPTLVWriterRef *w, uint8_t type, const void *bytes, size_t len) {
    return HAPTLVWriterAppend(w, &(const HAPTLV){.type = type, .value = {.bytes = bytes, .numBytes = len}});
}

static HAPError append_sep(HAPTLVWriterRef *w) {
    return HAPTLVWriterAppend(w, &(const HAPTLV){.type = 0x00, .value = {.bytes = NULL, .numBytes = 0}});
}

static HAPError append_u8(HAPTLVWriterRef *w, uint8_t type, uint8_t v) {
    return append_tlv(w, type, &v, 1);
}

static HAPError append_u16(HAPTLVWriterRef *w, uint8_t type, uint16_t v) {
    uint8_t b[2];
    write_le16(b, v);
    return append_tlv(w, type, b, 2);
}

static HAPError append_u32(HAPTLVWriterRef *w, uint8_t type, uint32_t v) {
    uint8_t b[4];
    write_le32(b, v);
    return append_tlv(w, type, b, 4);
}

static int service_index(const HAPService *svc) {
    return (svc && svc->iid == kIID_CameraRTP1) ? 1 : 0;
}

static uint8_t current_streaming_status(int svc_idx) {
    if (!cam.active[svc_idx] || cam.rg_shed_all)
        return 2; // Unavailable
    for (int i = 0; i < 2; ++i) {
        if (cam.transports[i].in_use && cam.transports[i].svc_idx == svc_idx)
            return 1; // In Use
    }
    return 0; // Available
}

static void raise_streaming_status(int svc_idx) {
    if (!cam.server || cam.stopping)
        return;
    const HAPService *svc = svc_idx == 0 ? &cameraRTPService0 : &cameraRTPService1;
    const HAPCharacteristic *chr =
        (const HAPCharacteristic *)(svc_idx == 0 ? &camera0StreamingStatusChar : &camera1StreamingStatusChar);
    HAPAccessoryServerRaiseEvent(cam.server, chr, svc, &cameraAccessory);
}

// ---- Characteristic Read/Write Callbacks ----

static HAPError handle_identify(HAPAccessoryServerRef *server, const HAPAccessoryIdentifyRequest *req, void *ctx) {
    (void)server;
    (void)req;
    (void)ctx;
    return kHAPError_None;
}

static HAPError handle_streaming_status_read(HAPAccessoryServerRef *server,
                                             const HAPTLV8CharacteristicReadRequest *req,
                                             HAPTLVWriterRef *w, void *ctx) {
    (void)server;
    (void)ctx;
    return append_u8(w, 0x01, current_streaming_status(service_index(req->service)));
}

static HAPError handle_supported_rtp_read(HAPAccessoryServerRef *server,
                                          const HAPTLV8CharacteristicReadRequest *req,
                                          HAPTLVWriterRef *w, void *ctx) {
    (void)server;
    (void)req;
    (void)ctx;
    // Support AES_CM_128_HMAC_SHA1_80 (0x00) and AES_256_CM_HMAC_SHA1_80 (0x01)
    HAPError err = append_u8(w, 0x02, 0x00);
    if (!err) err = append_sep(w);
    if (!err) err = append_u8(w, 0x02, 0x01);
    return err;
}

static HAPError append_video_attr(HAPTLVWriterRef *w, uint16_t width, uint16_t height, uint8_t fps) {
    uint8_t buf[32];
    HAPTLVWriterRef sub;
    HAPTLVWriterCreate(&sub, buf, sizeof buf);
    HAPError err = append_u16(&sub, 0x01, width);
    if (!err) err = append_u16(&sub, 0x02, height);
    if (!err) err = append_u8(&sub, 0x03, fps);
    if (err) return err;
    void *bytes = NULL;
    size_t len = 0;
    HAPTLVWriterGetBuffer(&sub, &bytes, &len);
    return append_tlv(w, 0x03, bytes, len);
}

static HAPError handle_supported_video_read(HAPAccessoryServerRef *server,
                                            const HAPTLV8CharacteristicReadRequest *req,
                                            HAPTLVWriterRef *w, void *ctx) {
    (void)server;
    (void)req;
    (void)ctx;
    // Video Codec Parameters: Profile Baseline (0) + Main (1), Level 3.1 (0) + 3.2 (1) + 4.0 (2), Packetization Non-interleaved (0)
    uint8_t params_buf[64];
    HAPTLVWriterRef pw;
    HAPTLVWriterCreate(&pw, params_buf, sizeof params_buf);
    HAPError err = append_u8(&pw, 0x01, 0x00);
    if (!err) err = append_sep(&pw);
    if (!err) err = append_u8(&pw, 0x01, 0x01);
    if (!err) err = append_u8(&pw, 0x02, 0x00);
    if (!err) err = append_sep(&pw);
    if (!err) err = append_u8(&pw, 0x02, 0x01);
    if (!err) err = append_sep(&pw);
    if (!err) err = append_u8(&pw, 0x02, 0x02);
    if (!err) err = append_u8(&pw, 0x03, 0x00);
    if (err) return err;
    void *pbytes = NULL;
    size_t plen = 0;
    HAPTLVWriterGetBuffer(&pw, &pbytes, &plen);

    uint8_t cfg_buf[192];
    HAPTLVWriterRef cw;
    HAPTLVWriterCreate(&cw, cfg_buf, sizeof cfg_buf);
    err = append_u8(&cw, 0x01, 0x00); // H.264
    if (!err) err = append_tlv(&cw, 0x02, pbytes, plen);
    if (native_rtsp_1080p) {
        if (!err) err = append_video_attr(&cw, 1920, 1080, 30);
        if (!err) err = append_sep(&cw);
    }
    if (!err) err = append_video_attr(&cw, 1280, 720, 30);
    if (!err) err = append_sep(&cw);
    if (!err) err = append_video_attr(&cw, 640, 360, 30);
    if (!err) err = append_sep(&cw);
    if (!err) err = append_video_attr(&cw, 320, 240, 15);
    if (err) return err;
    void *cbytes = NULL;
    size_t clen = 0;
    HAPTLVWriterGetBuffer(&cw, &cbytes, &clen);
    return append_tlv(w, 0x01, cbytes, clen);
}

static HAPError handle_supported_audio_read(HAPAccessoryServerRef *server,
                                            const HAPTLV8CharacteristicReadRequest *req,
                                            HAPTLVWriterRef *w, void *ctx) {
    (void)server;
    (void)req;
    (void)ctx;
    // Default: 1-byte CodecType (Opus = 0x03), 16 kHz & 24 kHz VBR.
    // Opt-in --audio-16k-only advertises 16 kHz only for controlled hardware A/B comparison.
    uint8_t params_buf[32];
    HAPTLVWriterRef pw;
    HAPTLVWriterCreate(&pw, params_buf, sizeof params_buf);
    HAPError err = append_u8(&pw, 0x01, 0x01); // 1 channel
    if (!err) err = append_u8(&pw, 0x02, 0x00); // Variable bitrate
    if (!err) err = append_u8(&pw, 0x03, 0x01); // 16 kHz
    if (!native_audio_16k_only) {
        if (!err) err = append_sep(&pw);
        if (!err) err = append_u8(&pw, 0x03, 0x02); // 24 kHz
    }
    if (err) return err;
    void *pbytes = NULL;
    size_t plen = 0;
    HAPTLVWriterGetBuffer(&pw, &pbytes, &plen);

    uint8_t cfg_buf[64];
    HAPTLVWriterRef cw;
    HAPTLVWriterCreate(&cw, cfg_buf, sizeof cfg_buf);
    err = append_u8(&cw, 0x01, 0x03); // Opus (1-byte TLV matching HAP-NodeJS, Scrypted, go2rtc, Aqara G3)
    if (!err) err = append_tlv(&cw, 0x02, pbytes, plen);
    if (err) return err;
    void *cbytes = NULL;
    size_t clen = 0;
    HAPTLVWriterGetBuffer(&cw, &cbytes, &clen);

    err = append_tlv(w, 0x01, cbytes, clen);
    if (!err) err = append_u8(w, 0x02, 0x00); // Comfort noise unsupported
    return err;
}

static bool parse_srtp_params(const uint8_t *bytes, size_t len, srtp_params_t *out) {
    memset(out, 0, sizeof *out);
    HAPTLVReaderRef r;
    HAPTLVReaderCreate(&r, (void *)bytes, len);
    bool got_suite = false, got_key = false, got_salt = false;
    for (;;) {
        bool found = false;
        HAPTLV tlv;
        if (HAPTLVReaderGetNext(&r, &found, &tlv) != kHAPError_None)
            return false;
        if (!found)
            break;
        const uint8_t *v = (const uint8_t *)tlv.value.bytes;
        if (tlv.type == 0x01 && tlv.value.numBytes == 1) {
            out->suite = v[0];
            got_suite = true;
        } else if (tlv.type == 0x02 && (tlv.value.numBytes == 16 || tlv.value.numBytes == 32)) {
            out->key_len = (uint8_t)tlv.value.numBytes;
            memcpy(out->key, v, out->key_len);
            got_key = true;
        } else if (tlv.type == 0x03 && tlv.value.numBytes == 14) {
            memcpy(out->salt, v, 14);
            got_salt = true;
        }
    }
    if (!got_suite || !got_key || !got_salt)
        return false;
    if (out->suite == 0 && out->key_len == 16)
        return true;
    if (out->suite == 1 && out->key_len == 32)
        return true;
    return false;
}

static bool parse_controller_addr(const uint8_t *bytes, size_t len,
                                  struct sockaddr_in *video_out, struct sockaddr_in *audio_out) {
    HAPTLVReaderRef r;
    HAPTLVReaderCreate(&r, (void *)bytes, len);
    bool got_ver = false, got_ip = false, got_vp = false, got_ap = false;
    uint8_t ver = 0;
    struct in_addr ip;
    uint16_t vport = 0, aport = 0;
    for (;;) {
        bool found = false;
        HAPTLV tlv;
        if (HAPTLVReaderGetNext(&r, &found, &tlv) != kHAPError_None)
            return false;
        if (!found)
            break;
        const uint8_t *v = (const uint8_t *)tlv.value.bytes;
        if (tlv.type == 0x01 && tlv.value.numBytes == 1) {
            ver = v[0];
            got_ver = true;
        } else if (tlv.type == 0x02 && tlv.value.numBytes > 0 && tlv.value.numBytes < 64) {
            char s[64];
            memcpy(s, v, tlv.value.numBytes);
            s[tlv.value.numBytes] = '\0';
            if (inet_pton(AF_INET, s, &ip) == 1)
                got_ip = true;
        } else if (tlv.type == 0x03 && tlv.value.numBytes == 2) {
            vport = read_le16(v);
            got_vp = vport != 0;
        } else if (tlv.type == 0x04 && tlv.value.numBytes == 2) {
            aport = read_le16(v);
            got_ap = aport != 0;
        }
    }
    if (!got_ver || ver != 0 || !got_ip || !got_vp || !got_ap)
        return false;
    memset(video_out, 0, sizeof *video_out);
    video_out->sin_family = AF_INET;
    video_out->sin_addr = ip;
    video_out->sin_port = htons(vport);
    memset(audio_out, 0, sizeof *audio_out);
    audio_out->sin_family = AF_INET;
    audio_out->sin_addr = ip;
    audio_out->sin_port = htons(aport);
    return true;
}

static HAPError encode_srtp_params(HAPTLVWriterRef *w, uint8_t outer_tag, const srtp_params_t *sp) {
    uint8_t buf[64];
    HAPTLVWriterRef sub;
    HAPTLVWriterCreate(&sub, buf, sizeof buf);
    HAPError err = append_u8(&sub, 0x01, sp->suite);
    if (!err) err = append_tlv(&sub, 0x02, sp->key, sp->key_len);
    if (!err) err = append_tlv(&sub, 0x03, sp->salt, 14);
    if (err) return err;
    void *bytes = NULL;
    size_t len = 0;
    HAPTLVWriterGetBuffer(&sub, &bytes, &len);
    return append_tlv(w, outer_tag, bytes, len);
}

static HAPError handle_setup_endpoints_write(HAPAccessoryServerRef *server,
                                             const HAPTLV8CharacteristicWriteRequest *req,
                                             HAPTLVReaderRef *r, void *ctx) {
    (void)server;
    (void)ctx;
    int svc_idx = service_index(req->service);
    uint64_t owner = owner_for_session(req->session);
    if (!owner)
        return kHAPError_InvalidState;

    // Parse request fields first before modifying state.
    bool got_sid = false, got_addr = false, got_vsrtp = false, got_asrtp = false;
    uint8_t sid[16];
    struct sockaddr_in remote_v, remote_a;
    srtp_params_t ctrl_v, ctrl_a;
    for (;;) {
        bool found = false;
        HAPTLV tlv;
        HAPError err = HAPTLVReaderGetNext(r, &found, &tlv);
        if (err)
            return kHAPError_InvalidData;
        if (!found)
            break;
        const uint8_t *v = (const uint8_t *)tlv.value.bytes;
        if (tlv.type == 0x01 && tlv.value.numBytes == 16) {
            memcpy(sid, v, 16);
            got_sid = true;
        } else if (tlv.type == 0x03) {
            got_addr = parse_controller_addr(v, tlv.value.numBytes, &remote_v, &remote_a);
        } else if (tlv.type == 0x04) {
            got_vsrtp = parse_srtp_params(v, tlv.value.numBytes, &ctrl_v);
        } else if (tlv.type == 0x05) {
            got_asrtp = parse_srtp_params(v, tlv.value.numBytes, &ctrl_a);
        }
    }

    // If this service already has a non-playing stale pending setup, clean it up.
    if (cam.pending[svc_idx].valid) {
        if (cam.pending[svc_idx].slot && !cam.pending[svc_idx].slot->playing &&
            cam.pending[svc_idx].owner == owner) {
            (void)end_stream(&cam.pool, owner, cam.pending[svc_idx].session_id);
        }
        clear_pending(svc_idx);
    }

    pending_setup_t *p = &cam.pending[svc_idx];
    p->valid = true;
    p->owner = owner;
    p->has_session_id = got_sid;
    if (got_sid)
        memcpy(p->session_id, sid, 16);

    if (!got_sid || !got_addr || !got_vsrtp || !got_asrtp || !cam.active[svc_idx]) {
        p->status = 2; // Error
        return kHAPError_None;
    }

    if (current_streaming_status(svc_idx) != 0 ||
        (cam.rg_shed_secondary && count_active_streams() >= 1)) {
        p->status = 1; // Busy
        return kHAPError_None;
    }

    HAPTime now = HAPPlatformClockGetCurrent();
    stream_slot *slot = reserve(&cam.pool, owner, sid, now);
    if (!slot) {
        p->status = 1; // Busy
        return kHAPError_None;
    }

    uint16_t vport = 0, aport = 0;
    int vfd = open_udp_socket(&vport);
    int afd = (vfd >= 0) ? open_udp_socket(&aport) : -1;
    if (vfd < 0 || afd < 0) {
        if (vfd >= 0) close(vfd);
        if (afd >= 0) close(afd);
        (void)end_stream(&cam.pool, owner, sid);
        p->status = 2;
        return kHAPError_None;
    }

    p->status = 0; // Success
    p->slot = slot;
    p->remote_video = remote_v;
    p->remote_audio = remote_a;
    p->video_fd = vfd;
    p->audio_fd = afd;
    p->local_video_port = vport;
    p->local_audio_port = aport;
    p->ctrl_video = ctrl_v;
    p->ctrl_audio = ctrl_a;

    // Generate fresh accessory SRTP keys, salts, and SSRCs matching requested crypto suite.
    p->acc_video.suite = ctrl_v.suite;
    p->acc_video.key_len = ctrl_v.key_len;
    HAPPlatformRandomNumberFill(p->acc_video.key, p->acc_video.key_len);
    HAPPlatformRandomNumberFill(p->acc_video.salt, 14);
    p->acc_video_ssrc = random_nonzero_u32();

    p->acc_audio.suite = ctrl_a.suite;
    p->acc_audio.key_len = ctrl_a.key_len;
    HAPPlatformRandomNumberFill(p->acc_audio.key, p->acc_audio.key_len);
    HAPPlatformRandomNumberFill(p->acc_audio.salt, 14);
    p->acc_audio_ssrc = random_nonzero_u32();

    return kHAPError_None;
}

static HAPError handle_setup_endpoints_read(HAPAccessoryServerRef *server,
                                            const HAPTLV8CharacteristicReadRequest *req,
                                            HAPTLVWriterRef *w, void *ctx) {
    (void)server;
    (void)ctx;
    int svc_idx = service_index(req->service);
    pending_setup_t *p = &cam.pending[svc_idx];
    uint64_t owner = owner_for_session(req->session);

    if (!p->valid) {
        return kHAPError_None; // Empty TLV "" in GET /accessories before SetupEndpoints write
    }
    if (p->owner != owner) {
        return append_u8(w, 0x02, 2); // Status = Error
    }
    HAPError err = kHAPError_None;
    if (p->has_session_id)
        err = append_tlv(w, 0x01, p->session_id, 16);
    if (!err) err = append_u8(w, 0x02, p->status);
    if (err || p->status != 0)
        return err;

    char ip_str[INET_ADDRSTRLEN];
    if (!inet_ntop(AF_INET, &bind_ip, ip_str, sizeof ip_str))
        return kHAPError_Unknown;

    uint8_t addr_buf[64];
    HAPTLVWriterRef aw;
    HAPTLVWriterCreate(&aw, addr_buf, sizeof addr_buf);
    err = append_u8(&aw, 0x01, 0x00); // IPv4
    if (!err) err = append_tlv(&aw, 0x02, ip_str, strlen(ip_str));
    if (!err) err = append_u16(&aw, 0x03, p->local_video_port);
    if (!err) err = append_u16(&aw, 0x04, p->local_audio_port);
    if (err) return err;
    void *abytes = NULL;
    size_t alen = 0;
    HAPTLVWriterGetBuffer(&aw, &abytes, &alen);

    err = append_tlv(w, 0x03, abytes, alen);
    if (!err) err = encode_srtp_params(w, 0x04, &p->acc_video);
    if (!err) err = encode_srtp_params(w, 0x05, &p->acc_audio);
    if (!err) err = append_u32(w, 0x06, p->acc_video_ssrc);
    if (!err) err = append_u32(w, 0x07, p->acc_audio_ssrc);
    return err;
}

typedef struct {
    uint16_t width, height;
    uint8_t fps;
    bool has_res, has_fps, has_pt, has_mtu, has_rtcp, has_vbr;
} video_request;

static void classify_video_start(cam_transport_t *t, const video_request *attrs, uint16_t vbr) {
    t->req_width = attrs->has_res ? attrs->width : 0;
    t->req_height = attrs->has_res ? attrs->height : 0;
    t->req_fps = attrs->has_fps ? attrs->fps : 0;
    t->live_ref_vbr = 0;
    if (t->req_width > 0 && t->req_width <= 640u) {
        t->video_mode = HK_VMODE_PREVIEW;
    } else if (t->req_width >= 1280u) {
        if (vbr > 0 && vbr <= 200u) {
            t->video_mode = HK_VMODE_CONSTRAINED;
        } else {
            t->video_mode = HK_VMODE_LIVE;
            t->live_ref_vbr = vbr;
        }
    } else if (vbr > 0 && vbr <= 200u) {
        t->video_mode = HK_VMODE_PREVIEW;
    } else {
        t->video_mode = HK_VMODE_LIVE;
        t->live_ref_vbr = vbr;
    }
}

static void classify_video_reconfigure(cam_transport_t *t, const video_request *attrs, uint16_t vbr) {
    if (attrs->has_res) {
        t->req_width = attrs->width;
        t->req_height = attrs->height;
    }
    if (attrs->has_fps)
        t->req_fps = attrs->fps;
    if (attrs->has_vbr && vbr > 0)
        t->video_max_bitrate = vbr;

    if (attrs->has_res && t->req_width <= 640u) {
        if (t->video_mode != HK_VMODE_PREVIEW)
            t->video_mode = HK_VMODE_LOW_RES;
        return;
    }
    if (t->req_width >= 1280u) {
        uint16_t ref = t->live_ref_vbr ? t->live_ref_vbr : 299u;
        uint16_t cur = t->video_max_bitrate;
        if (attrs->has_vbr && cur > 0) {
            if (cur >= ref || (t->live_ref_vbr == 0 && cur > 200u)) {
                t->video_mode = HK_VMODE_LIVE;
                if (cur > t->live_ref_vbr) t->live_ref_vbr = cur;
            } else {
                t->video_mode = HK_VMODE_CONSTRAINED;
            }
        } else if (attrs->has_res) {
            if (cur == 0 || cur >= ref || (t->live_ref_vbr == 0 && cur > 200u))
                t->video_mode = HK_VMODE_LIVE;
            else
                t->video_mode = HK_VMODE_CONSTRAINED;
        }
        return;
    }
    // Controller omitted resolution in both START and RECONFIGURE: preserve session-origin context.
    if (attrs->has_vbr && vbr > 0) {
        if (vbr > 200u) {
            t->video_mode = HK_VMODE_LIVE;
            if (vbr > t->live_ref_vbr) t->live_ref_vbr = vbr;
        } else if (t->video_mode == HK_VMODE_LIVE || t->video_mode == HK_VMODE_CONSTRAINED) {
            t->video_mode = HK_VMODE_CONSTRAINED;
        } else {
            t->video_mode = HK_VMODE_PREVIEW;
        }
    }
}

static void parse_selected_video_rtp(const uint8_t *bytes, size_t len, video_request *attrs,
                                     uint8_t *pt, uint16_t *mtu, uint32_t *rtcp_ms,
                                     uint16_t *max_bitrate_kbps) {
    HAPTLVReaderRef r;
    HAPTLVReaderCreate(&r, (void *)bytes, len);
    for (;;) {
        bool found = false;
        HAPTLV tlv;
        if (HAPTLVReaderGetNext(&r, &found, &tlv) != kHAPError_None || !found)
            break;
        if (tlv.type == 0x03) {
            HAPTLVReaderRef ar;
            HAPTLVReaderCreate(&ar, (void *)tlv.value.bytes, tlv.value.numBytes);
            HAPTLV a;
            bool got_w = false, got_h = false;
            while (HAPTLVReaderGetNext(&ar, &found, &a) == kHAPError_None && found) {
                const uint8_t *v = a.value.bytes;
                if (a.type == 1 && a.value.numBytes == 2) { attrs->width = read_le16(v); got_w = true; }
                if (a.type == 2 && a.value.numBytes == 2) { attrs->height = read_le16(v); got_h = true; }
                if (a.type == 3 && a.value.numBytes == 1) { attrs->fps = v[0]; attrs->has_fps = true; }
            }
            if (got_w && got_h && attrs->width > 0 && attrs->height > 0)
                attrs->has_res = true;
        } else if (tlv.type == 0x04) { // Video RTP Parameters
            HAPTLVReaderRef rr;
            HAPTLVReaderCreate(&rr, (void *)tlv.value.bytes, tlv.value.numBytes);
            for (;;) {
                bool rf = false;
                HAPTLV rt;
                if (HAPTLVReaderGetNext(&rr, &rf, &rt) != kHAPError_None || !rf)
                    break;
                const uint8_t *v = (const uint8_t *)rt.value.bytes;
                if (rt.type == 0x01 && rt.value.numBytes == 1) {
                    if (v[0] >= 96 && v[0] <= 127) {
                        *pt = v[0];
                        attrs->has_pt = true;
                    }
                } else if (rt.type == 0x03 && rt.value.numBytes == 2 && max_bitrate_kbps) {
                    *max_bitrate_kbps = read_le16(v);
                    attrs->has_vbr = true;
                } else if (rt.type == 0x04 && rt.value.numBytes == 4) {
                    uint32_t bits = read_le32(v);
                    float sec = 0.5f;
                    memcpy(&sec, &bits, sizeof sec);
                    if (sec >= 0.5f && sec <= 10.0f) {
                        *rtcp_ms = (uint32_t)(sec * 1000.0f);
                        attrs->has_rtcp = true;
                    }
                } else if (rt.type == 0x05 && rt.value.numBytes == 2) {
                    uint16_t m = read_le16(v);
                    if (m >= 256 && m <= PACKET_LIMIT - 20) {
                        *mtu = m;
                        attrs->has_mtu = true;
                    }
                }
            }
        }
    }
}

static void parse_selected_audio_rtp(const uint8_t *bytes, size_t len,
                                     uint8_t *pt, uint8_t *ptime, uint32_t *sample_rate,
                                     uint32_t *rtcp_ms) {
    HAPTLVReaderRef r;
    HAPTLVReaderCreate(&r, (void *)bytes, len);
    for (;;) {
        bool found = false;
        HAPTLV tlv;
        if (HAPTLVReaderGetNext(&r, &found, &tlv) != kHAPError_None || !found)
            break;
        if (tlv.type == 0x02) { // Audio Codec Parameters
            HAPTLVReaderRef cr;
            HAPTLVReaderCreate(&cr, (void *)tlv.value.bytes, tlv.value.numBytes);
            for (;;) {
                bool cf = false;
                HAPTLV ct;
                if (HAPTLVReaderGetNext(&cr, &cf, &ct) != kHAPError_None || !cf)
                    break;
                if (ct.type == 0x03 && ct.value.numBytes == 1) {
                    uint8_t sr = ((const uint8_t *)ct.value.bytes)[0];
                    if (sr == 1)
                        *sample_rate = 16000;
                    else if (sr == 2)
                        *sample_rate = 24000;
                } else if (ct.type == 0x04 && ct.value.numBytes == 1) {
                    uint8_t v = ((const uint8_t *)ct.value.bytes)[0];
                    if (v == 20 || v == 60)
                        *ptime = v;
                }
            }
        } else if (tlv.type == 0x03) { // Audio RTP Parameters
            HAPTLVReaderRef rr;
            HAPTLVReaderCreate(&rr, (void *)tlv.value.bytes, tlv.value.numBytes);
            for (;;) {
                bool rf = false;
                HAPTLV rt;
                if (HAPTLVReaderGetNext(&rr, &rf, &rt) != kHAPError_None || !rf)
                    break;
                const uint8_t *v = (const uint8_t *)rt.value.bytes;
                if (rt.type == 0x01 && rt.value.numBytes == 1) {
                    if (v[0] >= 96 && v[0] <= 127)
                        *pt = v[0];
                } else if (rt.type == 0x04 && rt.value.numBytes == 4) {
                    uint32_t bits = read_le32(v);
                    float sec = 5.0f;
                    memcpy(&sec, &bits, sizeof sec);
                    if (sec >= 0.5f && sec <= 10.0f)
                        *rtcp_ms = (uint32_t)(sec * 1000.0f);
                }
            }
        }
    }
}

static HAPError handle_selected_rtp_read(HAPAccessoryServerRef *server,
                                         const HAPTLV8CharacteristicReadRequest *req,
                                         HAPTLVWriterRef *w, void *ctx) {
    (void)server;
    (void)ctx;
    int svc_idx = service_index(req->service);
    if (cam.selected_len[svc_idx] == 0)
        return kHAPError_None;
    // Replay saved top-level TLVs
    HAPTLVReaderRef r;
    HAPTLVReaderCreate(&r, cam.selected_raw[svc_idx], cam.selected_len[svc_idx]);
    for (;;) {
        bool found = false;
        HAPTLV tlv;
        HAPError err = HAPTLVReaderGetNext(&r, &found, &tlv);
        if (err || !found)
            return err;
        err = HAPTLVWriterAppend(w, &tlv);
        if (err)
            return err;
    }
}

static HAPError handle_selected_rtp_write(HAPAccessoryServerRef *server,
                                          const HAPTLV8CharacteristicWriteRequest *req,
                                          HAPTLVReaderRef *r, void *ctx) {
    (void)server;
    (void)ctx;
    int svc_idx = service_index(req->service);
    uint64_t owner = owner_for_session(req->session);
    if (!owner)
        return kHAPError_InvalidState;

    bool got_ctrl = false;
    uint8_t sid[16];
    bool got_sid = false;
    uint8_t cmd = 0xff;
    uint8_t video_pt = 99;
    uint16_t video_mtu = 1378;
    uint16_t video_max_bitrate = 0;
    video_request attrs = {0};
    uint32_t rtcp_ms = 500;
    uint8_t audio_pt = 110;
    uint8_t audio_ptime = 20;
    uint32_t audio_sample_rate = 16000;
    uint32_t audio_rtcp_ms = 5000;

    // Save raw TLVs for subsequent reads if needed
    HAPTLVWriterRef save_w;
    HAPTLVWriterCreate(&save_w, cam.selected_raw[svc_idx], sizeof cam.selected_raw[svc_idx]);

    for (;;) {
        bool found = false;
        HAPTLV tlv;
        HAPError err = HAPTLVReaderGetNext(r, &found, &tlv);
        if (err)
            return kHAPError_InvalidData;
        if (!found)
            break;
        (void)HAPTLVWriterAppend(&save_w, &tlv);
        if (tlv.type == 0x01) { // Session Control
            got_ctrl = true;
            HAPTLVReaderRef cr;
            HAPTLVReaderCreate(&cr, (void *)tlv.value.bytes, tlv.value.numBytes);
            for (;;) {
                bool cf = false;
                HAPTLV ct;
                if (HAPTLVReaderGetNext(&cr, &cf, &ct) != kHAPError_None)
                    return kHAPError_InvalidData;
                if (!cf)
                    break;
                if (ct.type == 0x01 && ct.value.numBytes == 16) {
                    memcpy(sid, ct.value.bytes, 16);
                    got_sid = true;
                } else if (ct.type == 0x02 && ct.value.numBytes == 1) {
                    cmd = ((const uint8_t *)ct.value.bytes)[0];
                }
            }
        } else if (tlv.type == 0x02) { // Selected Video Parameters
            parse_selected_video_rtp((const uint8_t *)tlv.value.bytes, tlv.value.numBytes, &attrs,
                                     &video_pt, &video_mtu, &rtcp_ms, &video_max_bitrate);
        } else if (tlv.type == 0x03) { // Selected Audio Parameters
            parse_selected_audio_rtp((const uint8_t *)tlv.value.bytes, tlv.value.numBytes,
                                     &audio_pt, &audio_ptime, &audio_sample_rate, &audio_rtcp_ms);
        }
    }

    if (!got_ctrl || !got_sid || cmd > 4)
        return kHAPError_InvalidData;

    void *sbytes = NULL;
    size_t slen = 0;
    HAPTLVWriterGetBuffer(&save_w, &sbytes, &slen);

    if (cmd == 0) { // END_SESSION
        bool ended = end_stream(&cam.pool, owner, sid);
        if (cam.pending[svc_idx].valid && cam.pending[svc_idx].owner == owner &&
            memcmp(cam.pending[svc_idx].session_id, sid, 16) == 0) {
            clear_pending(svc_idx);
        }
        cam.selected_len[svc_idx] = 0;
        raise_streaming_status(svc_idx);
        update_frame_timer();
        return ended ? kHAPError_None : kHAPError_None; // idempotent end
    }

    if (cmd == 1) { // START_SESSION
        pending_setup_t *p = &cam.pending[svc_idx];
        if (!p->valid || p->status != 0 || p->owner != owner || !p->slot ||
            memcmp(p->session_id, sid, 16) != 0) {
            return kHAPError_InvalidState;
        }
        cam_transport_t *t = NULL;
        for (int i = 0; i < 2; ++i) {
            if (!cam.transports[i].in_use) {
                t = &cam.transports[i];
                break;
            }
        }
        if (!t)
            return kHAPError_OutOfResources;

        HAPRawBufferZero(t, sizeof *t);
        t->in_use = true;
        t->svc_idx = svc_idx;
        t->slot = p->slot;
        t->video_fd = p->video_fd;
        t->audio_fd = p->audio_fd;
        t->remote_video = p->remote_video;
        t->remote_audio = p->remote_audio;
        t->local_video_ssrc = p->acc_video_ssrc;
        t->local_audio_ssrc = p->acc_audio_ssrc;
        t->video_max_bitrate = video_max_bitrate;
        classify_video_start(t, &attrs, video_max_bitrate);
        t->window_start = HAPPlatformClockGetCurrent();
        t->audio_pt = audio_pt;
        t->audio_ptime = audio_ptime;
        t->audio_sample_rate = audio_sample_rate;
        t->audio_seq = 1;
        talk_pacer_init(&t->talk_pacer, TALK_PACER_DEFAULT_PREFILL);
        t->talk_pacer.burst_recovery = native_burst_talk;
        if (native_burst_talk) talk_rx_enable(t->audio_fd, &t->rx);
        if (native_burst_talk || native_rtsp_1080p)
            fprintf(stderr, "[hap] video-request svc=%d requested=%ux%u fps=%u hint=%u mode=%s\n",
                    svc_idx, (unsigned)t->req_width, (unsigned)t->req_height,
                    (unsigned)t->req_fps, (unsigned)t->video_max_bitrate,
                    hk_vmode_name(t->video_mode));
        fprintf(stderr,
                "[hap] stream start: svc=%d vpt=%u mtu=%u vbr=%u apt=%u sr=%u ptime=%u hd=%d a16k=%d\n",
                svc_idx, (unsigned)video_pt, (unsigned)video_mtu, (unsigned)video_max_bitrate,
                (unsigned)audio_pt, (unsigned)audio_sample_rate, (unsigned)audio_ptime,
                native_half_duplex_talk ? 1 : 0, native_audio_16k_only ? 1 : 0);
        t->talk.ssrc = random_nonzero_u32();
        t->talk.sequence = (uint16_t)random_nonzero_u32();
        t->talk.timestamp = random_nonzero_u32();
        t->talk.start = true;
        t->last_talk_ms = 0;
        t->talk_pcm8_len = 0;
        t->rtcp_interval_ms = rtcp_ms;
        t->next_rtcp_ms = HAPPlatformClockGetCurrent();
        t->audio_rtcp_interval_ms = audio_rtcp_ms;
        t->next_audio_rtcp_ms = HAPPlatformClockGetCurrent();

        // Transfer fd ownership out of pending before any failure path
        p->video_fd = -1;
        p->audio_fd = -1;

        if (!init_srtp_ctx(&t->tx_ctx, ssrc_any_outbound, &p->acc_video) ||
            !init_srtp_ctx(&t->rx_ctx, ssrc_any_inbound, &p->ctrl_video) ||
            !init_srtp_ctx(&t->audio_tx_ctx, ssrc_any_outbound, &p->acc_audio) ||
            !init_srtp_ctx(&t->audio_rx_ctx, ssrc_any_inbound, &p->ctrl_audio)) {
            release_transport(t);
            clear_pending(svc_idx);
            return kHAPError_Unknown;
        }

        // Zero raw SRTP keys in pending immediately once loaded into libsrtp
        stream_slot *slot = p->slot;
        clear_pending(svc_idx);

        if (HAPPlatformFileHandleRegister(
                &t->video_handle, t->video_fd,
                (HAPPlatformFileHandleEvent){.isReadyForReading = true},
                on_video_udp_readable, t) != kHAPError_None ||
            HAPPlatformFileHandleRegister(
                &t->audio_handle, t->audio_fd,
                (HAPPlatformFileHandleEvent){.isReadyForReading = true},
                on_audio_udp_readable, t) != kHAPError_None) {
            release_transport(t);
            return kHAPError_OutOfResources;
        }

        relay_client rc = {
            .ssrc = t->local_video_ssrc,
            .seq = 1,
            .mtu = video_mtu,
            .pt = video_pt,
            .synced = false,
        };
        if (!activate(slot, owner, sid, HAPPlatformClockGetCurrent(), rc, t, release_transport)) {
            release_transport(t);
            return kHAPError_InvalidState;
        }

        cam.selected_len[svc_idx] = slen;
        raise_streaming_status(svc_idx);
        update_frame_timer();
        return kHAPError_None;
    }

    // SUSPEND (2), RESUME (3), RECONFIGURE (4)
    for (int i = 0; i < 2; ++i) {
        stream_slot *s = &cam.pool.slots[i];
        if (s->playing && s->owner == owner && memcmp(s->id, sid, 16) == 0 && s->transport) {
            cam_transport_t *t = (cam_transport_t *)s->transport;
            if (cmd == 2) {
                t->suspended = true;
                t->video_cur.active = false;
                talk_pace_stop(t);
                talk_pacer_clear(&t->talk_pacer);
                if (s->speaker)
                    (void)talk(&cam.pool, owner, sid, false);
                t->talk.start = true;
                t->talk_pcm8_len = 0;
                t->talk_have_prev = false;
            } else if (cmd == 3) {
                t->suspended = false;
                t->video_cur.active = false;
                s->video.synced = false;
            } else if (cmd == 4) {
                video_window(t, HAPPlatformClockGetCurrent(), true);
                uint16_t prev_w = t->req_width;
                uint16_t prev_h = t->req_height;
                hk_video_mode_t prev_mode = t->video_mode;
                if (attrs.has_mtu)
                    s->video.mtu = video_mtu;
                if (attrs.has_rtcp)
                    t->rtcp_interval_ms = rtcp_ms;
                classify_video_reconfigure(t, &attrs, video_max_bitrate);
                if (attrs.has_res || t->req_width != prev_w || t->req_height != prev_h ||
                    t->video_mode != prev_mode)
                    t->sps_logged = false;
                if (native_burst_talk || native_rtsp_1080p)
                    fprintf(stderr, "[hap] reconfigure svc=%d requested=%ux%u fps=%u hint=%u mode=%s\n",
                            svc_idx, (unsigned)t->req_width, (unsigned)t->req_height,
                            (unsigned)t->req_fps, (unsigned)t->video_max_bitrate,
                            hk_vmode_name(t->video_mode));
                update_frame_timer();
            }
            cam.selected_len[svc_idx] = slen;
            return kHAPError_None;
        }
    }
    return kHAPError_InvalidState;
}

static HAPError handle_active_read(HAPAccessoryServerRef *server,
                                   const HAPUInt8CharacteristicReadRequest *req,
                                   uint8_t *value, void *ctx) {
    (void)server;
    (void)ctx;
    *value = cam.active[service_index(req->service)] ? 1 : 0;
    return kHAPError_None;
}

static HAPError handle_active_write(HAPAccessoryServerRef *server,
                                    const HAPUInt8CharacteristicWriteRequest *req,
                                    uint8_t value, void *ctx) {
    (void)ctx;
    int svc_idx = service_index(req->service);
    bool next = (value != 0);
    if (cam.active[svc_idx] != next) {
        cam.active[svc_idx] = next;
        HAPAccessoryServerRaiseEvent(server, req->characteristic, req->service, req->accessory);
        raise_streaming_status(svc_idx);
    }
    return kHAPError_None;
}

static HAPError handle_mic_mute_read(HAPAccessoryServerRef *server,
                                     const HAPBoolCharacteristicReadRequest *req,
                                     bool *value, void *ctx) {
    (void)server;
    (void)req;
    (void)ctx;
    *value = cam.mic_mute;
    return kHAPError_None;
}

static HAPError handle_mic_mute_write(HAPAccessoryServerRef *server,
                                      const HAPBoolCharacteristicWriteRequest *req,
                                      bool value, void *ctx) {
    (void)ctx;
    if (cam.mic_mute != value) {
        cam.mic_mute = value;
        HAPAccessoryServerRaiseEvent(server, req->characteristic, req->service, req->accessory);
    }
    return kHAPError_None;
}

static HAPError handle_mic_volume_read(HAPAccessoryServerRef *server,
                                       const HAPUInt8CharacteristicReadRequest *req,
                                       uint8_t *value, void *ctx) {
    (void)server;
    (void)req;
    (void)ctx;
    *value = cam.mic_volume;
    return kHAPError_None;
}

static HAPError handle_mic_volume_write(HAPAccessoryServerRef *server,
                                        const HAPUInt8CharacteristicWriteRequest *req,
                                        uint8_t value, void *ctx) {
    (void)ctx;
    if (value > 100)
        value = 100;
    if (cam.mic_volume != value) {
        cam.mic_volume = value;
        HAPAccessoryServerRaiseEvent(server, req->characteristic, req->service, req->accessory);
    }
    return kHAPError_None;
}

static HAPError handle_speaker_mute_read(HAPAccessoryServerRef *server,
                                         const HAPBoolCharacteristicReadRequest *req,
                                         bool *value, void *ctx) {
    (void)server;
    (void)req;
    (void)ctx;
    *value = cam.speaker_mute;
    return kHAPError_None;
}

static HAPError handle_speaker_mute_write(HAPAccessoryServerRef *server,
                                          const HAPBoolCharacteristicWriteRequest *req,
                                          bool value, void *ctx) {
    (void)ctx;
    if (cam.speaker_mute != value) {
        cam.speaker_mute = value;
        fprintf(stderr, "[hap] speaker mute=%d vol=%u\n", cam.speaker_mute ? 1 : 0, (unsigned)cam.speaker_volume);
        if (value) {
            for (int i = 0; i < 2; ++i) {
                stream_slot *s = &cam.pool.slots[i];
                if (s->playing && s->speaker)
                    (void)talk(&cam.pool, s->owner, s->id, false);
                if (cam.transports[i].in_use) {
                    talk_pace_stop(&cam.transports[i]);
                    talk_pacer_clear(&cam.transports[i].talk_pacer);
                    log_talkback_stats(&cam.transports[i], "mute");
                    cam.transports[i].talk.start = true;
                    cam.transports[i].talk_pcm8_len = 0;
                    cam.transports[i].talk_have_prev = false;
                }
            }
        }
        HAPAccessoryServerRaiseEvent(server, req->characteristic, req->service, req->accessory);
    }
    return kHAPError_None;
}

static HAPError handle_speaker_volume_read(HAPAccessoryServerRef *server,
                                           const HAPUInt8CharacteristicReadRequest *req,
                                           uint8_t *value, void *ctx) {
    (void)server;
    (void)req;
    (void)ctx;
    *value = cam.speaker_volume;
    return kHAPError_None;
}

static HAPError handle_speaker_volume_write(HAPAccessoryServerRef *server,
                                            const HAPUInt8CharacteristicWriteRequest *req,
                                            uint8_t value, void *ctx) {
    (void)ctx;
    if (value > 100)
        value = 100;
    if (cam.speaker_volume != value) {
        cam.speaker_volume = value;
        fprintf(stderr, "[hap] speaker mute=%d vol=%u\n", cam.speaker_mute ? 1 : 0, (unsigned)cam.speaker_volume);
        HAPAccessoryServerRaiseEvent(server, req->characteristic, req->service, req->accessory);
    }
    return kHAPError_None;
}

static HAPError handle_motion_detected_read(HAPAccessoryServerRef *server,
                                            const HAPBoolCharacteristicReadRequest *req,
                                            bool *value, void *ctx) {
    (void)server;
    (void)req;
    (void)ctx;
    *value = cam.motion_filter.reported_active;
    return kHAPError_None;
}

static HAPError handle_motion_name_read(HAPAccessoryServerRef *server,
                                        const HAPStringCharacteristicReadRequest *req,
                                        char *value, size_t maxValueBytes, void *ctx) {
    (void)server;
    (void)req;
    (void)ctx;
    static const char kName[] = "Motion";
    if (sizeof kName > maxValueBytes)
        return kHAPError_OutOfResources;
    memcpy(value, kName, sizeof kName);
    return kHAPError_None;
}

static HAPError handle_motion_status_active_read(HAPAccessoryServerRef *server,
                                                 const HAPBoolCharacteristicReadRequest *req,
                                                 bool *value, void *ctx) {
    (void)server;
    (void)req;
    (void)ctx;
    *value = cam.motion_filter.sensor_active;
    return kHAPError_None;
}

static HAPError handle_motion_status_fault_read(HAPAccessoryServerRef *server,
                                                const HAPUInt8CharacteristicReadRequest *req,
                                                uint8_t *value, void *ctx) {
    (void)server;
    (void)req;
    (void)ctx;
    *value = cam.motion_filter.sensor_fault ? 1u : 0u;
    return kHAPError_None;
}

// ---- Attribute Database Definitions ----

#define DEFINE_CAMERA_RTP_CHARS(N, BASE_IID) \
static const HAPTLV8Characteristic camera##N##SupportedVideoChar = { \
    .format = kHAPCharacteristicFormat_TLV8, \
    .iid = BASE_IID + 1, \
    .characteristicType = &kHAPCharacteristicType_SupportedVideoStreamConfiguration, \
    .debugDescription = kHAPCharacteristicDebugDescription_SupportedVideoStreamConfiguration, \
    .properties = { .readable = true }, \
    .callbacks = { .handleRead = handle_supported_video_read } \
}; \
static const HAPTLV8Characteristic camera##N##SupportedAudioChar = { \
    .format = kHAPCharacteristicFormat_TLV8, \
    .iid = BASE_IID + 2, \
    .characteristicType = &kHAPCharacteristicType_SupportedAudioStreamConfiguration, \
    .debugDescription = kHAPCharacteristicDebugDescription_SupportedAudioStreamConfiguration, \
    .properties = { .readable = true }, \
    .callbacks = { .handleRead = handle_supported_audio_read } \
}; \
static const HAPTLV8Characteristic camera##N##SupportedRTPChar = { \
    .format = kHAPCharacteristicFormat_TLV8, \
    .iid = BASE_IID + 3, \
    .characteristicType = &kHAPCharacteristicType_SupportedRTPConfiguration, \
    .debugDescription = kHAPCharacteristicDebugDescription_SupportedRTPConfiguration, \
    .properties = { .readable = true }, \
    .callbacks = { .handleRead = handle_supported_rtp_read } \
}; \
static const HAPTLV8Characteristic camera##N##SelectedRTPChar = { \
    .format = kHAPCharacteristicFormat_TLV8, \
    .iid = BASE_IID + 4, \
    .characteristicType = &kHAPCharacteristicType_SelectedRTPStreamConfiguration, \
    .debugDescription = kHAPCharacteristicDebugDescription_SelectedRTPStreamConfiguration, \
    .properties = { .readable = true, .writable = true }, \
    .callbacks = { .handleRead = handle_selected_rtp_read, .handleWrite = handle_selected_rtp_write } \
}; \
static const HAPTLV8Characteristic camera##N##SetupEndpointsChar = { \
    .format = kHAPCharacteristicFormat_TLV8, \
    .iid = BASE_IID + 5, \
    .characteristicType = &kHAPCharacteristicType_SetupEndpoints, \
    .debugDescription = kHAPCharacteristicDebugDescription_SetupEndpoints, \
    .properties = { .readable = true, .writable = true, .ip = { .supportsWriteResponse = true } }, \
    .callbacks = { .handleRead = handle_setup_endpoints_read, .handleWrite = handle_setup_endpoints_write } \
}; \
static const HAPTLV8Characteristic camera##N##StreamingStatusChar = { \
    .format = kHAPCharacteristicFormat_TLV8, \
    .iid = BASE_IID + 6, \
    .characteristicType = &kHAPCharacteristicType_StreamingStatus, \
    .debugDescription = kHAPCharacteristicDebugDescription_StreamingStatus, \
    .properties = { .readable = true, .supportsEventNotification = true }, \
    .callbacks = { .handleRead = handle_streaming_status_read } \
}; \
static const HAPUInt8Characteristic camera##N##ActiveChar = { \
    .format = kHAPCharacteristicFormat_UInt8, \
    .iid = BASE_IID + 7, \
    .characteristicType = &kHAPCharacteristicType_Active, \
    .debugDescription = kHAPCharacteristicDebugDescription_Active, \
    .properties = { .readable = true, .writable = true, .supportsEventNotification = true }, \
    .constraints = { .minimumValue = 0, .maximumValue = 1, .stepValue = 1 }, \
    .callbacks = { .handleRead = handle_active_read, .handleWrite = handle_active_write } \
}; \
static const HAPService cameraRTPService##N = { \
    .iid = BASE_IID, \
    .serviceType = &kHAPServiceType_CameraRTPStreamManagement, \
    .debugDescription = kHAPServiceDebugDescription_CameraRTPStreamManagement, \
    .properties = { .primaryService = false }, \
    .characteristics = (const HAPCharacteristic *const[]) { \
        &camera##N##SupportedVideoChar, \
        &camera##N##SupportedAudioChar, \
        &camera##N##SupportedRTPChar, \
        &camera##N##SelectedRTPChar, \
        &camera##N##SetupEndpointsChar, \
        &camera##N##StreamingStatusChar, \
        &camera##N##ActiveChar, \
        NULL \
    } \
};

DEFINE_CAMERA_RTP_CHARS(0, kIID_CameraRTP0)
DEFINE_CAMERA_RTP_CHARS(1, kIID_CameraRTP1)

static const HAPBoolCharacteristic microphoneMuteChar = {
    .format = kHAPCharacteristicFormat_Bool,
    .iid = kIID_Microphone_Mute,
    .characteristicType = &kHAPCharacteristicType_Mute,
    .debugDescription = kHAPCharacteristicDebugDescription_Mute,
    .properties = { .readable = true, .writable = true, .supportsEventNotification = true },
    .callbacks = { .handleRead = handle_mic_mute_read, .handleWrite = handle_mic_mute_write }
};

static const HAPUInt8Characteristic microphoneVolumeChar = {
    .format = kHAPCharacteristicFormat_UInt8,
    .iid = kIID_Microphone_Volume,
    .characteristicType = &kHAPCharacteristicType_Volume,
    .debugDescription = kHAPCharacteristicDebugDescription_Volume,
    .properties = { .readable = true, .writable = true, .supportsEventNotification = true },
    .units = kHAPCharacteristicUnits_Percentage,
    .constraints = { .minimumValue = 0, .maximumValue = 100, .stepValue = 1 },
    .callbacks = { .handleRead = handle_mic_volume_read, .handleWrite = handle_mic_volume_write }
};

static const HAPService microphoneService = {
    .iid = kIID_Microphone,
    .serviceType = &kHAPServiceType_Microphone,
    .debugDescription = kHAPServiceDebugDescription_Microphone,
    .characteristics = (const HAPCharacteristic *const[]) { &microphoneMuteChar, &microphoneVolumeChar, NULL }
};

static const HAPBoolCharacteristic speakerMuteChar = {
    .format = kHAPCharacteristicFormat_Bool,
    .iid = kIID_Speaker_Mute,
    .characteristicType = &kHAPCharacteristicType_Mute,
    .debugDescription = kHAPCharacteristicDebugDescription_Mute,
    .properties = { .readable = true, .writable = true, .supportsEventNotification = true },
    .callbacks = { .handleRead = handle_speaker_mute_read, .handleWrite = handle_speaker_mute_write }
};

static const HAPUInt8Characteristic speakerVolumeChar = {
    .format = kHAPCharacteristicFormat_UInt8,
    .iid = kIID_Speaker_Volume,
    .characteristicType = &kHAPCharacteristicType_Volume,
    .debugDescription = kHAPCharacteristicDebugDescription_Volume,
    .properties = { .readable = true, .writable = true, .supportsEventNotification = true },
    .units = kHAPCharacteristicUnits_Percentage,
    .constraints = { .minimumValue = 0, .maximumValue = 100, .stepValue = 1 },
    .callbacks = { .handleRead = handle_speaker_volume_read, .handleWrite = handle_speaker_volume_write }
};

static const HAPService speakerService = {
    .iid = kIID_Speaker,
    .serviceType = &kHAPServiceType_Speaker,
    .debugDescription = kHAPServiceDebugDescription_Speaker,
    .characteristics = (const HAPCharacteristic *const[]) { &speakerMuteChar, &speakerVolumeChar, NULL }
};

static const HAPBoolCharacteristic motionDetectedChar = {
    .format = kHAPCharacteristicFormat_Bool,
    .iid = kIID_MotionSensor_Detected,
    .characteristicType = &kHAPCharacteristicType_MotionDetected,
    .debugDescription = kHAPCharacteristicDebugDescription_MotionDetected,
    .properties = { .readable = true, .supportsEventNotification = true },
    .callbacks = { .handleRead = handle_motion_detected_read }
};

static const HAPStringCharacteristic motionNameChar = {
    .format = kHAPCharacteristicFormat_String,
    .iid = kIID_MotionSensor_Name,
    .characteristicType = &kHAPCharacteristicType_Name,
    .debugDescription = kHAPCharacteristicDebugDescription_Name,
    .properties = { .readable = true },
    .constraints = { .maxLength = 64 },
    .callbacks = { .handleRead = handle_motion_name_read }
};

static const HAPBoolCharacteristic motionStatusActiveChar = {
    .format = kHAPCharacteristicFormat_Bool,
    .iid = kIID_MotionSensor_StatusActive,
    .characteristicType = &kHAPCharacteristicType_StatusActive,
    .debugDescription = kHAPCharacteristicDebugDescription_StatusActive,
    .properties = { .readable = true, .supportsEventNotification = true },
    .callbacks = { .handleRead = handle_motion_status_active_read }
};

static const HAPUInt8Characteristic motionStatusFaultChar = {
    .format = kHAPCharacteristicFormat_UInt8,
    .iid = kIID_MotionSensor_StatusFault,
    .characteristicType = &kHAPCharacteristicType_StatusFault,
    .debugDescription = kHAPCharacteristicDebugDescription_StatusFault,
    .properties = { .readable = true, .supportsEventNotification = true },
    .constraints = { .minimumValue = 0, .maximumValue = 1, .stepValue = 1 },
    .callbacks = { .handleRead = handle_motion_status_fault_read }
};

static const HAPService motionSensorService = {
    .iid = kIID_MotionSensor,
    .serviceType = &kHAPServiceType_MotionSensor,
    .debugDescription = kHAPServiceDebugDescription_MotionSensor,
    .characteristics = (const HAPCharacteristic *const[]) {
        &motionDetectedChar,
        &motionNameChar,
        &motionStatusActiveChar,
        &motionStatusFaultChar,
        NULL
    }
};

static HAPAccessory cameraAccessory = {
    .aid = 1,
    .category = kHAPAccessoryCategory_IPCameras,
    .name = native_name,
    .manufacturer = "Native Lab",
    .model = "A0005 Cam",
    .serialNumber = native_serial,
    .firmwareVersion = "1",
    .hardwareVersion = "1",
    .services = (const HAPService *const[]) {
        &accessoryInformationService,
        &hapProtocolInformationService,
        &pairingService,
        &cameraRTPService0,
        &cameraRTPService1,
        &microphoneService,
        &speakerService,
        &motionSensorService,
        NULL
    },
    .callbacks = { .identify = handle_identify }
};

// ---- Session Lifecycle Callbacks ----

static void handle_session_accept(HAPAccessoryServerRef *server, HAPSessionRef *session, void *ctx) {
    (void)server;
    (void)ctx;
    for (size_t i = 0; i < 8; ++i) {
        if (!session_map[i].session) {
            session_map[i].session = session;
            session_map[i].owner = next_owner_id++;
            return;
        }
    }
}

static void handle_session_invalidate(HAPAccessoryServerRef *server, HAPSessionRef *session, void *ctx) {
    (void)server;
    (void)ctx;
    uint64_t owner = 0;
    for (size_t i = 0; i < 8; ++i) {
        if (session_map[i].session == session) {
            owner = session_map[i].owner;
            session_map[i].session = NULL;
            session_map[i].owner = 0;
            break;
        }
    }
    if (!owner)
        return;
    sweep(&cam.pool, owner, HAPPlatformClockGetCurrent());
    for (int i = 0; i < 2; ++i) {
        if (cam.pending[i].valid && cam.pending[i].owner == owner)
            clear_pending(i);
    }
}

// ---- ADK Main.c Application Hooks ----

// Stubs referenced only by ADK Lightbulb DB.c (not used in cameraAccessory, dead-stripped at link time).
HAPError IdentifyAccessory(HAPAccessoryServerRef *s, const HAPAccessoryIdentifyRequest *r, void *c) {
    return handle_identify(s, r, c);
}
HAPError HandleLightBulbOnRead(HAPAccessoryServerRef *s, const HAPBoolCharacteristicReadRequest *r, bool *v, void *c) {
    (void)s; (void)r; (void)c; *v = false; return kHAPError_None;
}
HAPError HandleLightBulbOnWrite(HAPAccessoryServerRef *s, const HAPBoolCharacteristicWriteRequest *r, bool v, void *c) {
    (void)s; (void)r; (void)v; (void)c; return kHAPError_None;
}

void AppInitialize(HAPAccessoryServerOptions *opts, HAPPlatform *platform, HAPAccessoryServerCallbacks *cbs) {
    (void)opts;
    (void)platform;
    cbs->handleSessionAccept = handle_session_accept;
    cbs->handleSessionInvalidate = handle_session_invalidate;
}

void AppCreate(HAPAccessoryServerRef *server, HAPPlatformKeyValueStoreRef keyValueStore) {
    memset(&cam, 0, sizeof cam);
    cam.server = server;
    cam.kv = keyValueStore;
    cam.active[0] = true;
    cam.active[1] = true;
    cam.mic_volume = 100;
    cam.speaker_mute = false;
    cam.speaker_volume = 100;
    for (int i = 0; i < 2; ++i) {
        cam.pending[i].video_fd = -1;
        cam.pending[i].audio_fd = -1;
        cam.transports[i].video_fd = -1;
        cam.transports[i].audio_fd = -1;
    }
    for (int i = 0; i < 256; ++i)
        cam.ulaw_lut[i] = ulaw_to_pcm16_init((uint8_t)i);
    if (srtp_init() != srtp_err_status_ok) {
        fputs("Native HAP camera stopped: srtp_init failed\n", stderr);
        exit(1);
    }
    cam.srtp_ready = true;
    if (native_rtsp_conf) {
        if (!rtsp_client_configure(native_rtsp_conf, on_rtsp_video_rtp, on_rtsp_audio_rtp, NULL) ||
            !snapshot_client_configure(native_rtsp_conf)) {
            fputs("Native HAP camera stopped: invalid or unsafe RTSP/snapshot config\n", stderr);
            exit(1);
        }
        rtsp_client_set_video_drain(cam_video_has_pending, cam_video_drain_step, NULL);
        if (!init_opus_encoder()) {
            fputs("Native HAP camera stopped: opus_encoder_create failed\n", stderr);
            exit(1);
        }

        int oerr = 0;
        cam.opus_dec = opus_decoder_create(8000, 1, &oerr);
        if (!cam.opus_dec || oerr != OPUS_OK) {
            fputs("Native HAP camera stopped: opus_decoder_create failed\n", stderr);
            exit(1);
        }
        opus_decoder_ctl(cam.opus_dec, OPUS_SET_COMPLEXITY(0));
    }
    (void)HAPPlatformTimerRegister(&cam.sweep_timer, HAPPlatformClockGetCurrent() + 1000, sweep_tick, NULL);
    {
        motion_filter_cfg_t mcfg = {
            .debounce_ms = native_motion_debounce_ms,
            .hold_ms = native_motion_hold_ms,
            .cooldown_ms = native_motion_cooldown_ms,
            .ir_suppress_ms = native_nv_status_file ? 3000u : 0u,
            .clear_stale_ms = 3000u,
            .fault_ms = 5000u,
        };
        motion_filter_init(&cam.motion_filter, &mcfg);
    }
    if (native_resource_guard) {
        rg_cfg_t rcfg = {
            .sample_interval_ms = native_guard_interval_ms ? native_guard_interval_ms : 5000u,
            .soft_cpu_pct = 75u,
            .hard_cpu_pct = 85u,
            .recover_cpu_pct = 70u,
            .soft_memfree_kb = 73728u,
            .hard_memfree_kb = 65536u,
            .hard_hap_rss_kb = 16384u,
            .soft_dvr_txq_b = 100000u,
            .hard_dvr_txq_b = 150000u,
            .recover_dvr_txq_b = 80000u,
            .cooldown_ms = native_guard_cooldown_ms ? native_guard_cooldown_ms : 20000u,
        };
        resource_guard_init(&cam.rg, &rcfg, native_guard_proc, native_has_dvr_ip, native_dvr_ip);
    }
    if (native_motion_file) {
        (void)HAPPlatformTimerRegister(&cam.motion_timer, HAPPlatformClockGetCurrent() + 50, motion_tick, NULL);
    }
}

void AppAccessoryServerStart(void) {
    HAPAccessoryServerStart(cam.server, &cameraAccessory);
}

void AccessoryServerHandleUpdatedState(HAPAccessoryServerRef *server, void *ctx) {
    (void)server;
    (void)ctx;
}

const HAPAccessory *AppGetAccessoryInfo(void) {
    return &cameraAccessory;
}

void AppRelease(void) {
    cam.stopping = true;
    if (cam.frame_timer) {
        HAPPlatformTimerDeregister(cam.frame_timer);
        cam.frame_timer = 0;
    }
    if (cam.audio_timer) {
        HAPPlatformTimerDeregister(cam.audio_timer);
        cam.audio_timer = 0;
    }
    if (cam.sweep_timer) {
        HAPPlatformTimerDeregister(cam.sweep_timer);
        cam.sweep_timer = 0;
    }
    if (cam.motion_timer) {
        HAPPlatformTimerDeregister(cam.motion_timer);
        cam.motion_timer = 0;
    }
    rtsp_client_shutdown();
    snapshot_client_shutdown();
    if (cam.opus_enc) {
        opus_encoder_destroy(cam.opus_enc);
        cam.opus_enc = NULL;
    }
    if (cam.opus_dec) {
        opus_decoder_destroy(cam.opus_dec);
        cam.opus_dec = NULL;
    }
    for (int i = 0; i < 2; ++i) {
        if (cam.pool.slots[i].owner)
            sweep(&cam.pool, cam.pool.slots[i].owner, HAPPlatformClockGetCurrent());
        clear_pending(i);
    }
    if (cam.srtp_ready) {
        srtp_shutdown();
        cam.srtp_ready = false;
    }
}

void AppDeinitialize(void) {}
