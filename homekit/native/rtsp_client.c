// Single-threaded, non-blocking RFC 2326 / RFC 2617 HTTP Digest RTSP TCP interleaved client
// integrated with ADK's HAPPlatformRunLoop. Zero threads, zero dynamic heap churn, zero secret logging.
#include "rtsp_client.h"
#include "HAP.h"
#include "HAPPlatform+Init.h"
#include "HAPPlatformFileHandle.h"
#include "HAPPlatformRunLoop+Init.h"
#include "mbedtls/md5.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef enum {
    RTSP_IDLE = 0,
    RTSP_CONNECTING,
    RTSP_DESCRIBE,
    RTSP_SETUP_VIDEO,
    RTSP_SETUP_AUDIO,
    RTSP_SETUP_SPEAKER,
    RTSP_PLAY,
    RTSP_PLAYING,
} rtsp_state_t;

static struct {
    bool configured;
    bool wanted;
    struct in_addr host_ip;
    char host_str[32];
    uint16_t port;
    char path[128];
    char user[64];
    char pass[128];

    rtsp_rtp_cb on_video;
    rtsp_rtp_cb on_audio;
    void *cb_ctx;
    rtsp_has_pending_cb has_pending_video;
    rtsp_drain_step_cb drain_video_step;
    void *drain_ctx;

    int fd;
    HAPPlatformFileHandleRef fh;
    HAPPlatformTimerRef retry_timer;
    HAPPlatformTimerRef keepalive_timer;
    HAPPlatformTimerRef drain_timer;
    HAPPlatformTimerRef finish_timer;
    int finish_fd;
    rtsp_state_t state;
    uint32_t cseq;
    bool auth_tried;
    bool backchannel_req;
    char realm[128];
    char nonce[128];
    char qop[32];
    uint32_t nc;
    char session[96];
    char video_url[256];
    char audio_url[256];
    char speaker_url[256];
    bool has_audio;
    bool has_speaker;
    bool speaker_ready;
    uint8_t speaker_chan;

    uint8_t tx_buf[8192];
    size_t tx_len;
    size_t tx_off;

    uint8_t rx_buf[65536];
    size_t rx_len;

    uint32_t cb_max_ms;
    uint32_t cb_over8;
    uint32_t cb_gt15;
    uint32_t cb_gt40;
    uint32_t cb_yields;
    uint32_t cb_turns;
    uint32_t rx_buf_max;

    uint32_t target_vbr_kbps;
    uint32_t sent_vbr_kbps;
    char target_mode[16];
    char sent_mode[16];
} rc;

// Fair media scheduling budgets: cap single-turn RTSP ingest work by read size,
// RTP packet count, and monotonic wall-clock time so 1080p IDR bursts cannot starve
// inbound talkback UDP reads or the 20 ms speaker pacer timer.
#define RTSP_RX_READ_CHUNK_BYTES 4096u
#define RTSP_MAX_PKTS_PER_TURN   6u
#define RTSP_MAX_RECVS_PER_TURN  4u
#define RTSP_TURN_BUDGET_US      8000u
#define RTSP_DRAIN_DELAY_MS      1u

static uint64_t rtsp_mono_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
    return (uint64_t)HAPPlatformClockGetCurrent() * 1000ull;
}

static void md5_hex(const char *in, char out[33]) {
    uint8_t digest[16];
    mbedtls_md5_ret((const unsigned char *)in, strlen(in), digest);
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; ++i) {
        out[2 * i] = hex[digest[i] >> 4];
        out[2 * i + 1] = hex[digest[i] & 0x0f];
    }
    out[32] = '\0';
}

static bool is_private_or_loopback(struct in_addr a) {
    uint32_t ip = ntohl(a.s_addr);
    return ip == 0x7f000001u || (ip >> 24) == 10u || (ip >> 20) == 0xac1u || (ip >> 16) == 0xc0a8u;
}

static void trim_crlf(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\r' || s[n - 1] == '\n' || s[n - 1] == ' ' || s[n - 1] == '\t'))
        s[--n] = '\0';
}

bool rtsp_client_configure(const char *conf_path, rtsp_rtp_cb on_video, rtsp_rtp_cb on_audio, void *ctx) {
    memset(&rc, 0, sizeof rc);
    rc.fd = -1;
    rc.finish_fd = -1;
    if (!conf_path || !on_video)
        return false;

    int fd = open(conf_path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
        st.st_uid != geteuid() || (st.st_mode & 0777) != 0600 || st.st_size <= 0 || st.st_size > 1024) {
        if (fd >= 0) close(fd);
        return false;
    }

    char buf[1025];
    ssize_t nr = read(fd, buf, (size_t)st.st_size);
    close(fd);
    if (nr != st.st_size) {
        HAPRawBufferZero(buf, sizeof buf);
        return false;
    }
    buf[nr] = '\0';

    rc.port = 554;
    snprintf(rc.path, sizeof rc.path, "/stream1");
    bool got_host = false;

    char *p = buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        trim_crlf(p);
        if (*p && *p != '#') {
            char *eq = strchr(p, '=');
            if (eq) {
                *eq = '\0';
                const char *k = p;
                const char *v = eq + 1;
                if (!strcmp(k, "host")) {
                    if (inet_pton(AF_INET, v, &rc.host_ip) == 1 && is_private_or_loopback(rc.host_ip)) {
                        snprintf(rc.host_str, sizeof rc.host_str, "%s", v);
                        got_host = true;
                    }
                } else if (!strcmp(k, "port")) {
                    long pv = strtol(v, NULL, 10);
                    if (pv >= 1 && pv <= 65535)
                        rc.port = (uint16_t)pv;
                } else if (!strcmp(k, "path") && v[0] == '/' && strlen(v) < sizeof rc.path) {
                    snprintf(rc.path, sizeof rc.path, "%s", v);
                } else if (!strcmp(k, "user") && strlen(v) < sizeof rc.user) {
                    snprintf(rc.user, sizeof rc.user, "%s", v);
                } else if (!strcmp(k, "pass") && strlen(v) < sizeof rc.pass) {
                    snprintf(rc.pass, sizeof rc.pass, "%s", v);
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    HAPRawBufferZero(buf, sizeof buf);

    if (!got_host) {
        HAPRawBufferZero(&rc, sizeof rc);
        rc.fd = -1;
        return false;
    }

    rc.on_video = on_video;
    rc.on_audio = on_audio;
    rc.cb_ctx = ctx;
    rc.configured = true;
    return true;
}

bool rtsp_client_enabled(void) {
    return rc.configured;
}

void rtsp_client_set_video_drain(rtsp_has_pending_cb has_pending,
                                 rtsp_drain_step_cb drain_step,
                                 void *ctx) {
    rc.has_pending_video = has_pending;
    rc.drain_video_step = drain_step;
    rc.drain_ctx = ctx;
}

static bool video_pending(void) {
    return rc.state == RTSP_PLAYING && rc.has_pending_video && rc.drain_video_step &&
           rc.has_pending_video(rc.drain_ctx);
}

static bool drain_video_budget(uint64_t deadline_us, unsigned *pkts_done) {
    if (!video_pending())
        return true;
    if (*pkts_done >= RTSP_MAX_PKTS_PER_TURN ||
        (*pkts_done > 0 && rtsp_mono_us() >= deadline_us)) {
        return false;
    }
    unsigned rem = RTSP_MAX_PKTS_PER_TURN - *pkts_done;
    unsigned emitted = rc.drain_video_step(rem, deadline_us, rc.drain_ctx);
    *pkts_done += emitted;
    return !video_pending();
}

static void close_socket(void);
static void schedule_retry(void);
static void on_socket_event(HAPPlatformFileHandleRef h, HAPPlatformFileHandleEvent ev, void *ctx);

static void update_socket_interests(void) {
    if (!rc.fh || rc.fd < 0)
        return;
    bool want_write = (rc.state == RTSP_CONNECTING) || (rc.tx_off < rc.tx_len);
    // Pause TCP read readiness while complete frames are already buffered for drain_timer,
    // preventing select() from busy-spinning while letting audio UDP & timers run first.
    bool want_read = (rc.state != RTSP_CONNECTING) && (rc.drain_timer == 0);
    HAPPlatformFileHandleUpdateInterests(
        rc.fh,
        (HAPPlatformFileHandleEvent){.isReadyForReading = want_read,
                                     .isReadyForWriting = want_write},
        on_socket_event, NULL);
}

static void build_digest_header(const char *method, const char *uri, char *out, size_t cap) {
    out[0] = '\0';
    if (!rc.nonce[0] || !rc.user[0])
        return;
    char tmp[512], ha1[33], ha2[33], resp[33];
    snprintf(tmp, sizeof tmp, "%s:%s:%s", rc.user, rc.realm, rc.pass);
    md5_hex(tmp, ha1);
    snprintf(tmp, sizeof tmp, "%s:%s", method, uri);
    md5_hex(tmp, ha2);
    if (rc.qop[0]) {
        rc.nc++;
        char nc_hex[16], cnonce[17];
        snprintf(nc_hex, sizeof nc_hex, "%08x", rc.nc);
        uint8_t rnd[8];
        HAPPlatformRandomNumberFill(rnd, sizeof rnd);
        static const char hex[] = "0123456789abcdef";
        for (int i = 0; i < 8; ++i) {
            cnonce[2 * i] = hex[rnd[i] >> 4];
            cnonce[2 * i + 1] = hex[rnd[i] & 0x0f];
        }
        cnonce[16] = '\0';
        snprintf(tmp, sizeof tmp, "%s:%s:%s:%s:%s:%s", ha1, rc.nonce, nc_hex, cnonce, rc.qop, ha2);
        md5_hex(tmp, resp);
        snprintf(out, cap,
                 "Authorization: Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", "
                 "qop=%s, nc=%s, cnonce=\"%s\", response=\"%s\"\r\n",
                 rc.user, rc.realm, rc.nonce, uri, rc.qop, nc_hex, cnonce, resp);
    } else {
        snprintf(tmp, sizeof tmp, "%s:%s:%s", ha1, rc.nonce, ha2);
        md5_hex(tmp, resp);
        snprintf(out, cap,
                 "Authorization: Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", "
                 "response=\"%s\"\r\n",
                 rc.user, rc.realm, rc.nonce, uri, resp);
    }
    HAPRawBufferZero(tmp, sizeof tmp);
    HAPRawBufferZero(ha1, sizeof ha1);
}

static void tx_compact(void) {
    if (rc.tx_off == 0)
        return;
    if (rc.tx_off >= rc.tx_len) {
        rc.tx_off = 0;
        rc.tx_len = 0;
        return;
    }
    size_t rem = rc.tx_len - rc.tx_off;
    memmove(rc.tx_buf, rc.tx_buf + rc.tx_off, rem);
    rc.tx_len = rem;
    rc.tx_off = 0;
}

static bool tx_append(const uint8_t *data, size_t len) {
    if (rc.fd < 0 || !data || len == 0)
        return false;
    if (rc.tx_len + len > sizeof rc.tx_buf)
        tx_compact();
    if (rc.tx_len + len > sizeof rc.tx_buf)
        return false;
    memcpy(rc.tx_buf + rc.tx_len, data, len);
    rc.tx_len += len;
    if (rc.state != RTSP_CONNECTING) {
        while (rc.tx_off < rc.tx_len) {
            ssize_t n = send(rc.fd, rc.tx_buf + rc.tx_off, rc.tx_len - rc.tx_off, MSG_DONTWAIT);
            if (n > 0) {
                rc.tx_off += (size_t)n;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                break;
            } else {
                close_socket();
                schedule_retry();
                return false;
            }
        }
        if (rc.tx_off >= rc.tx_len) {
            rc.tx_off = 0;
            rc.tx_len = 0;
        }
    }
    update_socket_interests();
    return true;
}

static bool queue_request(const char *method, const char *uri, const char *extra_hdrs) {
    char auth[640];
    build_digest_header(method, uri, auth, sizeof auth);
    char sess[128] = "";
    if (rc.session[0])
        snprintf(sess, sizeof sess, "Session: %s\r\n", rc.session);
    char req[1536];
    int n = snprintf(req, sizeof req,
                     "%s %s RTSP/1.0\r\n"
                     "CSeq: %u\r\n"
                     "User-Agent: NestNativeHAP/1.0\r\n"
                     "%s%s%s\r\n",
                     method, uri, ++rc.cseq, auth, sess, extra_hdrs ? extra_hdrs : "");
    HAPRawBufferZero(auth, sizeof auth);
    if (n <= 0 || (size_t)n >= sizeof req) {
        HAPRawBufferZero(req, sizeof req);
        return false;
    }
    bool ok = tx_append((const uint8_t *)req, (size_t)n);
    HAPRawBufferZero(req, sizeof req);
    return ok;
}

static void base_url(char *out, size_t cap) {
    snprintf(out, cap, "rtsp://%s:%u%s", rc.host_str, (unsigned)rc.port, rc.path);
}

static void send_describe(void) {
    char uri[256];
    base_url(uri, sizeof uri);
    rc.state = RTSP_DESCRIBE;
    const char *hdrs = rc.backchannel_req
                           ? "Accept: application/sdp\r\nRequire: www.onvif.org/ver20/backchannel\r\n"
                           : "Accept: application/sdp\r\n";
    if (!queue_request("DESCRIBE", uri, hdrs)) {
        close_socket();
        schedule_retry();
    }
}

static void send_setup_video(void) {
    rc.state = RTSP_SETUP_VIDEO;
    if (!queue_request("SETUP", rc.video_url, "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n")) {
        close_socket();
        schedule_retry();
    }
}

static void send_setup_audio(void) {
    rc.state = RTSP_SETUP_AUDIO;
    if (!queue_request("SETUP", rc.audio_url, "Transport: RTP/AVP/TCP;unicast;interleaved=2-3\r\n")) {
        close_socket();
        schedule_retry();
    }
}

static void send_setup_speaker(void) {
    rc.state = RTSP_SETUP_SPEAKER;
    if (!queue_request("SETUP", rc.speaker_url, "Transport: RTP/AVP/TCP;unicast;interleaved=4-5\r\n")) {
        close_socket();
        schedule_retry();
    }
}

static void send_play(void) {
    char uri[256];
    char hdrs[160];
    base_url(uri, sizeof uri);
    rc.state = RTSP_PLAY;
    if (ntohl(rc.host_ip.s_addr) == 0x7f000001u &&
        (rc.target_vbr_kbps > 0 || rc.target_mode[0])) {
        size_t off = (size_t)snprintf(hdrs, sizeof hdrs, "Range: npt=0.000-\r\n");
        if (rc.target_vbr_kbps > 0 && off < sizeof hdrs)
            off += (size_t)snprintf(hdrs + off, sizeof hdrs - off,
                                    "X-HomeKit-Bitrate: %u\r\n", rc.target_vbr_kbps);
        if (rc.target_mode[0] && off < sizeof hdrs)
            (void)snprintf(hdrs + off, sizeof hdrs - off,
                           "X-HomeKit-Mode: %s\r\n", rc.target_mode);
        rc.sent_vbr_kbps = rc.target_vbr_kbps;
        snprintf(rc.sent_mode, sizeof rc.sent_mode, "%s", rc.target_mode);
    } else {
        snprintf(hdrs, sizeof hdrs, "Range: npt=0.000-\r\n");
    }
    if (!queue_request("PLAY", uri, hdrs)) {
        close_socket();
        schedule_retry();
    }
}

void rtsp_client_set_video_hint(uint32_t kbps, const char *mode) {
    if (!rc.configured)
        return;
    rc.target_vbr_kbps = kbps;
    if (mode && mode[0])
        snprintf(rc.target_mode, sizeof rc.target_mode, "%s", mode);
    else
        rc.target_mode[0] = '\0';
    bool changed = (kbps != rc.sent_vbr_kbps) || (strcmp(rc.target_mode, rc.sent_mode) != 0);
    if (rc.fd >= 0 && rc.state == RTSP_PLAYING && rc.session[0] &&
        ntohl(rc.host_ip.s_addr) == 0x7f000001u &&
        (kbps > 0 || rc.target_mode[0]) && changed) {
        char uri[256];
        char hdr[128];
        size_t off = 0;
        base_url(uri, sizeof uri);
        hdr[0] = '\0';
        if (kbps > 0)
            off += (size_t)snprintf(hdr + off, sizeof hdr - off, "X-HomeKit-Bitrate: %u\r\n", kbps);
        if (rc.target_mode[0] && off < sizeof hdr)
            (void)snprintf(hdr + off, sizeof hdr - off, "X-HomeKit-Mode: %s\r\n", rc.target_mode);
        if (queue_request("SET_PARAMETER", uri, hdr)) {
            rc.sent_vbr_kbps = kbps;
            snprintf(rc.sent_mode, sizeof rc.sent_mode, "%s", rc.target_mode);
        }
    }
}

void rtsp_client_set_target_bitrate(uint32_t kbps) {
    rtsp_client_set_video_hint(kbps, NULL);
}

static void keepalive_tick(HAPPlatformTimerRef t, void *ctx) {
    (void)t;
    (void)ctx;
    rc.keepalive_timer = 0;
    if (!rc.wanted || rc.state != RTSP_PLAYING || rc.fd < 0)
        return;
    char uri[256];
    base_url(uri, sizeof uri);
    if (sizeof rc.tx_buf - (rc.tx_len - rc.tx_off) >= 1536)
        (void)queue_request("OPTIONS", uri, "");
    (void)HAPPlatformTimerRegister(&rc.keepalive_timer, HAPPlatformClockGetCurrent() + 25000,
                                   keepalive_tick, NULL);
}

static bool extract_quoted(const char *line, const char *key, char *out, size_t cap) {
    const char *p = line;
    size_t klen = strlen(key);
    while ((p = strstr(p, key)) != NULL) {
        if (p == line || p[-1] == ' ' || p[-1] == ',' || p[-1] == '\t') {
            p += klen;
            if (*p == '=') {
                ++p;
                if (*p == '"') {
                    ++p;
                    const char *e = strchr(p, '"');
                    if (!e || (size_t)(e - p) >= cap)
                        return false;
                    memcpy(out, p, (size_t)(e - p));
                    out[e - p] = '\0';
                    return true;
                } else {
                    const char *e = p;
                    while (*e && *e != ',' && *e != ' ' && *e != '\r' && *e != '\n')
                        ++e;
                    if ((size_t)(e - p) >= cap)
                        return false;
                    memcpy(out, p, (size_t)(e - p));
                    out[e - p] = '\0';
                    return true;
                }
            }
        }
        ++p;
    }
    return false;
}

static void resolve_track_url(const char *content_base, const char *ctrl, char *out, size_t cap) {
    if (strncasecmp(ctrl, "rtsp://", 7) == 0) {
        snprintf(out, cap, "%s", ctrl);
        return;
    }
    char base[256];
    if (content_base && content_base[0]) {
        snprintf(base, sizeof base, "%s", content_base);
    } else {
        base_url(base, sizeof base);
    }
    size_t blen = strlen(base);
    if (ctrl[0] == '/') {
        // Absolute path on same host:port
        snprintf(out, cap, "rtsp://%s:%u%s", rc.host_str, (unsigned)rc.port, ctrl);
    } else if (blen > 0 && base[blen - 1] == '/') {
        snprintf(out, cap, "%s%s", base, ctrl);
    } else {
        snprintf(out, cap, "%s/%s", base, ctrl);
    }
}

static void flush_sdp_audio_section(bool audio_pcmu, bool audio_sendonly,
                                    const char *audio_ctrl, const char *content_base) {
    if (!audio_pcmu || !audio_ctrl[0])
        return;
    if (!audio_sendonly && !rc.has_audio) {
        resolve_track_url(content_base, audio_ctrl, rc.audio_url, sizeof rc.audio_url);
        rc.has_audio = true;
    } else if (audio_sendonly && !rc.has_speaker) {
        resolve_track_url(content_base, audio_ctrl, rc.speaker_url, sizeof rc.speaker_url);
        rc.has_speaker = true;
    }
}

static bool parse_sdp(const char *sdp, size_t sdp_len, const char *content_base) {
    char copy[4097];
    size_t clen = sdp_len < sizeof copy - 1 ? sdp_len : sizeof copy - 1;
    memcpy(copy, sdp, clen);
    copy[clen] = '\0';

    rc.video_url[0] = '\0';
    rc.audio_url[0] = '\0';
    rc.speaker_url[0] = '\0';
    rc.has_audio = false;
    rc.has_speaker = false;
    rc.speaker_ready = false;
    rc.speaker_chan = 4;

    int section = 0; // 0=session, 1=video, 2=audio
    bool audio_pcmu = false;
    bool audio_sendonly = false;
    char audio_ctrl[256] = "";

    char *p = copy;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        trim_crlf(p);
        if (strncmp(p, "m=video ", 8) == 0) {
            if (section == 2)
                flush_sdp_audio_section(audio_pcmu, audio_sendonly, audio_ctrl, content_base);
            section = 1;
        } else if (strncmp(p, "m=audio ", 8) == 0) {
            if (section == 2)
                flush_sdp_audio_section(audio_pcmu, audio_sendonly, audio_ctrl, content_base);
            section = 2;
            audio_pcmu = (strstr(p, " 0") != NULL);
            audio_sendonly = false;
            audio_ctrl[0] = '\0';
        } else if (section == 1 && strncmp(p, "a=control:", 10) == 0 && !rc.video_url[0]) {
            resolve_track_url(content_base, p + 10, rc.video_url, sizeof rc.video_url);
        } else if (section == 2) {
            if (strncasecmp(p, "a=rtpmap:", 9) == 0 && strstr(p, "PCMU/8000") != NULL)
                audio_pcmu = true;
            else if (strcmp(p, "a=sendonly") == 0)
                audio_sendonly = true;
            else if (strncmp(p, "a=control:", 10) == 0)
                snprintf(audio_ctrl, sizeof audio_ctrl, "%s", p + 10);
        }
        if (!nl) break;
        p = nl + 1;
    }
    if (section == 2)
        flush_sdp_audio_section(audio_pcmu, audio_sendonly, audio_ctrl, content_base);
    return rc.video_url[0] != '\0';
}

static const char *find_ci(const char *hay, const char *needle) {
    size_t nlen = strlen(needle);
    for (; *hay; ++hay) {
        if (strncasecmp(hay, needle, nlen) == 0)
            return hay;
    }
    return NULL;
}

static bool handle_rtsp_response(const char *hdrs, size_t hdr_len, const char *body, size_t body_len) {
    int status = 0;
    if (sscanf(hdrs, "RTSP/%*s %d", &status) != 1)
        return false;

    if (rc.state == RTSP_PLAYING) {
        // Response to keepalive OPTIONS; ignore
        return true;
    }

    if (status == 551 && rc.state == RTSP_DESCRIBE && rc.backchannel_req) {
        // Server does not support ONVIF backchannel (e.g., --speaker disabled); fall back to 1-way.
        rc.backchannel_req = false;
        rc.auth_tried = false;
        send_describe();
        return true;
    }

    if (status == 401 && !rc.auth_tried) {
        // Find WWW-Authenticate: Digest header
        const char *p = hdrs;
        const char *end = hdrs + hdr_len;
        bool parsed = false;
        while (p < end) {
            const char *nl = memchr(p, '\n', (size_t)(end - p));
            size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
            if (ll > 24 && strncasecmp(p, "WWW-Authenticate:", 17) == 0) {
                char line[512];
                size_t cl = ll < sizeof line - 1 ? ll : sizeof line - 1;
                memcpy(line, p, cl);
                line[cl] = '\0';
                const char *dig = find_ci(line, "Digest ");
                if (dig) {
                    rc.realm[0] = rc.nonce[0] = rc.qop[0] = '\0';
                    if (extract_quoted(dig + 7, "realm", rc.realm, sizeof rc.realm) &&
                        extract_quoted(dig + 7, "nonce", rc.nonce, sizeof rc.nonce)) {
                        (void)extract_quoted(dig + 7, "qop", rc.qop, sizeof rc.qop);
                        if (strstr(rc.qop, "auth") != NULL)
                            snprintf(rc.qop, sizeof rc.qop, "auth");
                        else
                            rc.qop[0] = '\0';
                        parsed = true;
                        break;
                    }
                }
            }
            if (!nl) break;
            p = nl + 1;
        }
        if (!parsed)
            return false;
        rc.auth_tried = true;
        if (rc.state == RTSP_DESCRIBE) send_describe();
        else if (rc.state == RTSP_SETUP_VIDEO) send_setup_video();
        else if (rc.state == RTSP_SETUP_AUDIO) send_setup_audio();
        else if (rc.state == RTSP_SETUP_SPEAKER) send_setup_speaker();
        else if (rc.state == RTSP_PLAY) send_play();
        return true;
    }

    if (status != 200) {
        if (rc.state == RTSP_SETUP_SPEAKER) {
            // Speaker backchannel SETUP rejected; keep 1-way video + mic active.
            rc.has_speaker = false;
            rc.speaker_ready = false;
            rc.auth_tried = false;
            send_play();
            return true;
        }
        return false;
    }
    rc.auth_tried = false;

    // Extract Session, Content-Base, and Transport headers if present
    char content_base[256] = "";
    char transport_hdr[256] = "";
    const char *p = hdrs;
    const char *end = hdrs + hdr_len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
        char line[300];
        size_t cl = ll < sizeof line - 1 ? ll : sizeof line - 1;
        memcpy(line, p, cl);
        line[cl] = '\0';
        trim_crlf(line);
        if (strncasecmp(line, "Session:", 8) == 0) {
            const char *v = line + 8;
            while (*v == ' ' || *v == '\t') ++v;
            const char *semi = strchr(v, ';');
            size_t sl = semi ? (size_t)(semi - v) : strlen(v);
            if (sl > 0 && sl < sizeof rc.session) {
                memcpy(rc.session, v, sl);
                rc.session[sl] = '\0';
            }
        } else if (strncasecmp(line, "Content-Base:", 13) == 0) {
            const char *v = line + 13;
            while (*v == ' ' || *v == '\t') ++v;
            snprintf(content_base, sizeof content_base, "%s", v);
        } else if (strncasecmp(line, "Transport:", 10) == 0) {
            const char *v = line + 10;
            while (*v == ' ' || *v == '\t') ++v;
            snprintf(transport_hdr, sizeof transport_hdr, "%s", v);
        }
        if (!nl) break;
        p = nl + 1;
    }

    if (rc.state == RTSP_DESCRIBE) {
        if (!parse_sdp(body, body_len, content_base))
            return false;
        send_setup_video();
    } else if (rc.state == RTSP_SETUP_VIDEO) {
        if (!rc.session[0])
            return false;
        if (rc.has_audio)
            send_setup_audio();
        else if (rc.has_speaker)
            send_setup_speaker();
        else
            send_play();
    } else if (rc.state == RTSP_SETUP_AUDIO) {
        if (rc.has_speaker)
            send_setup_speaker();
        else
            send_play();
    } else if (rc.state == RTSP_SETUP_SPEAKER) {
        int ch0 = 4, ch1 = 5;
        const char *iv = find_ci(transport_hdr, "interleaved=");
        if (iv && sscanf(iv + 12, "%d-%d", &ch0, &ch1) == 2 &&
            ch0 >= 0 && ch0 <= 255 && ch1 >= 0 && ch1 <= 255 && ch0 != ch1) {
            rc.speaker_chan = (uint8_t)ch0;
        }
        rc.speaker_ready = true;
        send_play();
    } else if (rc.state == RTSP_PLAY) {
        rc.state = RTSP_PLAYING;
        (void)HAPPlatformTimerRegister(&rc.keepalive_timer, HAPPlatformClockGetCurrent() + 25000,
                                       keepalive_tick, NULL);
    }
    return true;
}

static size_t parse_content_length(const char *hdrs, size_t hdr_len) {
    const char *p = hdrs;
    const char *end = hdrs + hdr_len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (ll > 15 && strncasecmp(p, "Content-Length:", 15) == 0) {
            long cl = strtol(p + 15, NULL, 10);
            return (cl > 0 && cl < 32768) ? (size_t)cl : 0;
        }
        if (!nl) break;
        p = nl + 1;
    }
    return 0;
}

static bool rx_has_complete_frame(void) {
    if (rc.rx_len == 0)
        return false;
    if (rc.rx_buf[0] == '$') {
        if (rc.rx_len < 4)
            return false;
        uint16_t flen = (uint16_t)(((uint16_t)rc.rx_buf[2] << 8) | rc.rx_buf[3]);
        return rc.rx_len >= (size_t)4 + flen;
    }
    for (size_t i = 0; i + 3 < rc.rx_len; ++i) {
        if (rc.rx_buf[i] == '\r' && rc.rx_buf[i + 1] == '\n' &&
            rc.rx_buf[i + 2] == '\r' && rc.rx_buf[i + 3] == '\n') {
            size_t body_len = parse_content_length((const char *)rc.rx_buf, i);
            return rc.rx_len >= i + 4 + body_len;
        }
    }
    return false;
}

static bool process_rx(uint64_t t0_us, unsigned *pkts_done, bool *yielded) {
    size_t consumed = 0;
    uint64_t deadline_us = t0_us + RTSP_TURN_BUDGET_US;
    unsigned rx_video_ingested = 0;
    while (consumed < rc.rx_len) {
        if (video_pending()) {
            if (!drain_video_budget(deadline_us, pkts_done)) {
                *yielded = true;
                break;
            }
        }
        uint8_t *cur = rc.rx_buf + consumed;
        size_t avail = rc.rx_len - consumed;

        if (cur[0] == '$') {
            if (avail < 4)
                break;
            uint8_t ch = cur[1];
            uint16_t flen = (uint16_t)(((uint16_t)cur[2] << 8) | cur[3]);
            if (avail < (size_t)4 + flen)
                break;
            if (*pkts_done >= RTSP_MAX_PKTS_PER_TURN ||
                rx_video_ingested >= 24u ||
                ((*pkts_done > 0 || rx_video_ingested > 0) && rtsp_mono_us() >= deadline_us)) {
                *yielded = true;
                break;
            }
            if (rc.state == RTSP_PLAYING) {
                if (ch == 0 && rc.on_video) {
                    rc.on_video(cur + 4, flen, rc.cb_ctx);
                    rx_video_ingested++;
                    if (rc.has_pending_video && rc.drain_video_step) {
                        if (video_pending() && !drain_video_budget(deadline_us, pkts_done)) {
                            consumed += (size_t)4 + flen;
                            *yielded = true;
                            break;
                        }
                    } else {
                        (*pkts_done)++;
                    }
                } else if (ch == 2 && rc.on_audio) {
                    rc.on_audio(cur + 4, flen, rc.cb_ctx);
                    (*pkts_done)++;
                }
            }
            consumed += (size_t)4 + flen;
            continue;
        }

        // RTSP text message: look for "\r\n\r\n"
        uint8_t *eoh = NULL;
        for (size_t i = 0; i + 3 < avail; ++i) {
            if (cur[i] == '\r' && cur[i + 1] == '\n' && cur[i + 2] == '\r' && cur[i + 3] == '\n') {
                eoh = cur + i;
                break;
            }
        }
        if (!eoh) {
            if (avail > 8192)
                return false; // oversized/malformed header
            break;
        }
        size_t hdr_len = (size_t)(eoh - cur);
        size_t body_len = parse_content_length((const char *)cur, hdr_len);
        size_t total = hdr_len + 4 + body_len;
        if (avail < total)
            break;
        bool ok = handle_rtsp_response((const char *)cur, hdr_len, (const char *)(eoh + 4), body_len);
        consumed += total;
        if (!ok)
            return false;
    }

    if (consumed > 0) {
        if (consumed < rc.rx_len)
            memmove(rc.rx_buf, rc.rx_buf + consumed, rc.rx_len - consumed);
        rc.rx_len -= consumed;
    }
    return true;
}

static void close_socket(void) {
    if (rc.drain_video_step)
        (void)rc.drain_video_step(0, 0, rc.drain_ctx);
    if (rc.drain_timer) {
        HAPPlatformTimerDeregister(rc.drain_timer);
        rc.drain_timer = 0;
    }
    if (rc.keepalive_timer) {
        HAPPlatformTimerDeregister(rc.keepalive_timer);
        rc.keepalive_timer = 0;
    }
    if (rc.fh) {
        HAPPlatformFileHandleDeregister(rc.fh);
        rc.fh = 0;
    }
    if (rc.fd >= 0) {
        close(rc.fd);
        rc.fd = -1;
    }
    rc.state = RTSP_IDLE;
    rc.tx_len = rc.tx_off = 0;
    rc.rx_len = 0;
    rc.session[0] = '\0';
    rc.nonce[0] = rc.realm[0] = rc.qop[0] = '\0';
    rc.speaker_url[0] = '\0';
    rc.has_speaker = false;
    rc.speaker_ready = false;
    rc.speaker_chan = 4;
    rc.auth_tried = false;
    rc.nc = 0;
    rc.sent_vbr_kbps = 0;
    rc.sent_mode[0] = '\0';
}

static void start_connect(void);

static void retry_tick(HAPPlatformTimerRef t, void *ctx) {
    (void)t;
    (void)ctx;
    rc.retry_timer = 0;
    if (rc.wanted && rc.fd < 0)
        start_connect();
}

static void schedule_retry(void) {
    if (!rc.wanted || rc.retry_timer)
        return;
    (void)HAPPlatformTimerRegister(&rc.retry_timer, HAPPlatformClockGetCurrent() + 1000,
                                   retry_tick, NULL);
}

static void rtsp_drain_turn(bool allow_recv);

static void drain_tick(HAPPlatformTimerRef t, void *ctx) {
    (void)t;
    (void)ctx;
    rc.drain_timer = 0;
    if (rc.fd < 0)
        return;
    rtsp_drain_turn(false);
    if (rc.fd >= 0 && !rc.drain_timer)
        update_socket_interests();
}

static void arm_drain_timer(void) {
    if (rc.fd < 0 || rc.drain_timer)
        return;
    if (HAPPlatformTimerRegister(&rc.drain_timer,
                                 HAPPlatformClockGetCurrent() + RTSP_DRAIN_DELAY_MS,
                                 drain_tick, NULL) == kHAPError_None) {
        update_socket_interests();
    }
}

static void rtsp_drain_turn(bool allow_recv) {
    if (rc.fd < 0)
        return;
    uint64_t t0_us = rtsp_mono_us();
    uint64_t deadline_us = t0_us + RTSP_TURN_BUDGET_US;
    unsigned pkts_done = 0;
    unsigned recvs = 0;
    bool yielded = false;

    // 0. Finish any pending outgoing SRTP packets from an in-flight IDR access unit first
    // before feeding new video packets into relay_source.
    if (video_pending()) {
        if (!drain_video_budget(deadline_us, &pkts_done))
            yielded = true;
    }

    // 1. Drain any complete frames already queued in rc.rx_buf next.
    if (!yielded && rc.rx_len > 0) {
        if (!process_rx(t0_us, &pkts_done, &yielded)) {
            close_socket();
            schedule_retry();
            return;
        }
        if (rc.fd < 0)
            return;
    }

    // 2. Read bounded 4 KB chunks while within outgoing-SRTP packet & monotonic wall-clock budget.
    while (allow_recv && !yielded && !video_pending() && rc.fd >= 0) {
        if (pkts_done >= RTSP_MAX_PKTS_PER_TURN ||
            (pkts_done > 0 && rtsp_mono_us() >= deadline_us) ||
            recvs >= RTSP_MAX_RECVS_PER_TURN) {
            yielded = true;
            break;
        }
        if (rc.rx_len >= sizeof rc.rx_buf) {
            if (video_pending() || rx_has_complete_frame()) {
                yielded = true;
                break;
            }
            close_socket();
            schedule_retry();
            return;
        }
        size_t space = sizeof rc.rx_buf - rc.rx_len;
        size_t want = (space > RTSP_RX_READ_CHUNK_BYTES) ? RTSP_RX_READ_CHUNK_BYTES : space;
        ssize_t n = recv(rc.fd, rc.rx_buf + rc.rx_len, want, MSG_DONTWAIT);
        if (n > 0) {
            recvs++;
            rc.rx_len += (size_t)n;
            if ((uint32_t)rc.rx_len > rc.rx_buf_max)
                rc.rx_buf_max = (uint32_t)rc.rx_len;
            if (!process_rx(t0_us, &pkts_done, &yielded)) {
                close_socket();
                schedule_retry();
                return;
            }
            if (rc.fd < 0)
                return;
        } else if (n == 0) {
            close_socket();
            schedule_retry();
            return;
        } else {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            close_socket();
            schedule_retry();
            return;
        }
    }

    if (yielded)
        rc.cb_yields++;

    // If pending video fragments or complete buffered frames still remain, arm a 1-shot
    // drain timer so work resumes cleanly after audio UDP & 20 ms pacer timers run.
    if (rc.fd >= 0 && (video_pending() || rx_has_complete_frame()))
        arm_drain_timer();

    uint64_t t1_us = rtsp_mono_us();
    uint64_t dt_us = (t1_us >= t0_us) ? (t1_us - t0_us) : 0ull;
    uint32_t cb_dt = (uint32_t)((dt_us + 500ull) / 1000ull);
    rc.cb_turns++;
    if (cb_dt > rc.cb_max_ms)
        rc.cb_max_ms = cb_dt;
    if (dt_us > RTSP_TURN_BUDGET_US)
        rc.cb_over8++;
    if (cb_dt > 15u)
        rc.cb_gt15++;
    if (cb_dt > 40u)
        rc.cb_gt40++;
}

static void on_socket_event(HAPPlatformFileHandleRef h, HAPPlatformFileHandleEvent ev, void *ctx) {
    (void)h;
    (void)ctx;
    if (rc.fd < 0)
        return;

    if (rc.state == RTSP_CONNECTING && ev.isReadyForWriting) {
        int so_err = 0;
        socklen_t sl = sizeof so_err;
        if (getsockopt(rc.fd, SOL_SOCKET, SO_ERROR, &so_err, &sl) != 0 || so_err != 0) {
            close_socket();
            schedule_retry();
            return;
        }
        send_describe();
    }

    if (ev.isReadyForWriting && rc.tx_off < rc.tx_len) {
        while (rc.tx_off < rc.tx_len) {
            ssize_t n = send(rc.fd, rc.tx_buf + rc.tx_off, rc.tx_len - rc.tx_off, MSG_DONTWAIT);
            if (n > 0) {
                rc.tx_off += (size_t)n;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                break;
            } else {
                close_socket();
                schedule_retry();
                return;
            }
        }
        if (rc.tx_off >= rc.tx_len) {
            rc.tx_off = 0;
            rc.tx_len = 0;
        }
        update_socket_interests();
    }

    if (ev.isReadyForReading && rc.fd >= 0) {
        rtsp_drain_turn(true);
    }
}

static void start_connect(void) {
    if (!rc.configured || rc.fd >= 0)
        return;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        schedule_retry();
        return;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fd);
        schedule_retry();
        return;
    }
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof dst);
    dst.sin_family = AF_INET;
    dst.sin_addr = rc.host_ip;
    dst.sin_port = htons(rc.port);

    int r = connect(fd, (struct sockaddr *)&dst, sizeof dst);
    if (r < 0 && errno != EINPROGRESS) {
        close(fd);
        schedule_retry();
        return;
    }
    rc.fd = fd;
    rc.backchannel_req = true;
    rc.speaker_ready = false;
    rc.speaker_chan = 4;
    rc.state = (r == 0) ? RTSP_DESCRIBE : RTSP_CONNECTING;
    if (HAPPlatformFileHandleRegister(
            &rc.fh, rc.fd,
            (HAPPlatformFileHandleEvent){.isReadyForReading = (r == 0), .isReadyForWriting = true},
            on_socket_event, NULL) != kHAPError_None) {
        close(fd);
        rc.fd = -1;
        rc.state = RTSP_IDLE;
        schedule_retry();
        return;
    }
    if (r == 0)
        send_describe();
}

// Once the authenticated TEARDOWN has been sent, stop the media callbacks
// immediately. Keep one half-closed fd briefly so a concurrent inbound RTP
// write cannot reset the peer before it reads the TEARDOWN. Never block.
static void finish_close(HAPPlatformTimerRef timer, void *ctx) {
    (void)ctx;
    if (!rc.finish_timer) return;
    if (!timer) HAPPlatformTimerDeregister(rc.finish_timer);
    rc.finish_timer = 0;
    uint8_t discard[1024];
    for (unsigned i = 0; i < 64; ++i)
        if (recv(rc.finish_fd, discard, sizeof discard, MSG_DONTWAIT) <= 0) break;
    close(rc.finish_fd);
    rc.finish_fd = -1;
}

void rtsp_client_start(void) {
    if (!rc.configured)
        return;
    finish_close(0, NULL);
    rc.wanted = true;
    if (rc.fd < 0 && !rc.retry_timer)
        start_connect();
}

void rtsp_client_stop(void) {
    rc.wanted = false;
    if (rc.fd >= 0)
        finish_close(0, NULL);
    if (rc.retry_timer) {
        HAPPlatformTimerDeregister(rc.retry_timer);
        rc.retry_timer = 0;
    }
    if (rc.fd >= 0 && rc.session[0] && rc.tx_off == rc.tx_len) {
        // Best-effort non-blocking TEARDOWN before closing socket (only when wire boundary is clean)
        char uri[256], auth[640], msg[1024];
        base_url(uri, sizeof uri);
        build_digest_header("TEARDOWN", uri, auth, sizeof auth);
        int n = snprintf(msg, sizeof msg,
                         "TEARDOWN %s RTSP/1.0\r\nCSeq: %u\r\n%sSession: %s\r\n\r\n",
                         uri, ++rc.cseq, auth, rc.session);
        HAPRawBufferZero(auth, sizeof auth);
        if (n > 0 && (size_t)n < sizeof msg) {
            if (send(rc.fd, msg, (size_t)n, MSG_DONTWAIT) == n &&
                shutdown(rc.fd, SHUT_WR) == 0 &&
                HAPPlatformTimerRegister(&rc.finish_timer, HAPPlatformClockGetCurrent() + 75,
                                         finish_close, NULL) == kHAPError_None) {
                rc.finish_fd = rc.fd;
                rc.fd = -1;
            }
            HAPRawBufferZero(msg, sizeof msg);
        }
    }
    close_socket();
}

void rtsp_client_shutdown(void) {
    rtsp_client_stop();
    finish_close(0, NULL);
    HAPRawBufferZero(&rc, sizeof rc);
    rc.fd = -1;
    rc.finish_fd = -1;
}

bool rtsp_client_speaker_ready(void) {
    return rc.configured && rc.fd >= 0 && rc.state == RTSP_PLAYING && rc.speaker_ready;
}

uint8_t rtsp_client_speaker_channel(void) {
    return rc.speaker_chan;
}

bool rtsp_client_send_speaker(const uint8_t *frame, size_t len) {
    if (!rtsp_client_speaker_ready() || !frame || len < 4 || frame[0] != '$')
        return false;
    return tx_append(frame, len);
}

void rtsp_client_take_stats(rtsp_client_stats_t *out) {
    if (out) {
        out->cb_max_ms = rc.cb_max_ms;
        out->cb_over8 = rc.cb_over8;
        out->cb_gt15 = rc.cb_gt15;
        out->cb_gt40 = rc.cb_gt40;
        out->cb_yields = rc.cb_yields;
        out->cb_turns = rc.cb_turns;
        out->rx_buf_max = rc.rx_buf_max;
    }
    rc.cb_max_ms = 0;
    rc.cb_over8 = 0;
    rc.cb_gt15 = 0;
    rc.cb_gt40 = 0;
    rc.cb_yields = 0;
    rc.cb_turns = 0;
    rc.rx_buf_max = 0;
}
