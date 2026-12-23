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

    int fd;
    HAPPlatformFileHandleRef fh;
    HAPPlatformTimerRef retry_timer;
    HAPPlatformTimerRef keepalive_timer;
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
} rc;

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

static void close_socket(void);
static void schedule_retry(void);
static void on_socket_event(HAPPlatformFileHandleRef h, HAPPlatformFileHandleEvent ev, void *ctx);

static void update_socket_interests(void) {
    if (!rc.fh || rc.fd < 0)
        return;
    bool want_write = (rc.state == RTSP_CONNECTING) || (rc.tx_off < rc.tx_len);
    HAPPlatformFileHandleUpdateInterests(
        rc.fh,
        (HAPPlatformFileHandleEvent){.isReadyForReading = (rc.state != RTSP_CONNECTING),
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
    base_url(uri, sizeof uri);
    rc.state = RTSP_PLAY;
    if (!queue_request("PLAY", uri, "Range: npt=0.000-\r\n")) {
        close_socket();
        schedule_retry();
    }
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

static bool process_rx(void) {
    size_t consumed = 0;
    while (consumed < rc.rx_len) {
        uint8_t *cur = rc.rx_buf + consumed;
        size_t avail = rc.rx_len - consumed;

        if (cur[0] == '$') {
            if (avail < 4)
                break;
            uint8_t ch = cur[1];
            uint16_t flen = (uint16_t)(((uint16_t)cur[2] << 8) | cur[3]);
            if (avail < (size_t)4 + flen)
                break;
            if (rc.state == RTSP_PLAYING) {
                if (ch == 0 && rc.on_video)
                    rc.on_video(cur + 4, flen, rc.cb_ctx);
                else if (ch == 2 && rc.on_audio)
                    rc.on_audio(cur + 4, flen, rc.cb_ctx);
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
        for (;;) {
            if (rc.rx_len >= sizeof rc.rx_buf) {
                close_socket();
                schedule_retry();
                return;
            }
            ssize_t n = recv(rc.fd, rc.rx_buf + rc.rx_len, sizeof rc.rx_buf - rc.rx_len, MSG_DONTWAIT);
            if (n > 0) {
                rc.rx_len += (size_t)n;
                if (!process_rx()) {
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

void rtsp_client_start(void) {
    if (!rc.configured)
        return;
    rc.wanted = true;
    if (rc.fd < 0 && !rc.retry_timer)
        start_connect();
}

void rtsp_client_stop(void) {
    rc.wanted = false;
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
            (void)send(rc.fd, msg, (size_t)n, MSG_DONTWAIT);
            (void)shutdown(rc.fd, SHUT_WR);
            // Drain unread incoming RTP bytes non-blockingly so Linux close() sends FIN, not RST.
            uint8_t drain[1024];
            for (int i = 0; i < 64; ++i) {
                if (recv(rc.fd, drain, sizeof drain, MSG_DONTWAIT) <= 0)
                    break;
            }
        }
    }
    close_socket();
}

void rtsp_client_shutdown(void) {
    rtsp_client_stop();
    HAPRawBufferZero(&rc, sizeof rc);
    rc.fd = -1;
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
