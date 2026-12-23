// Single-threaded, non-blocking RFC 2617 HTTP Digest JPEG snapshot client integrated
// with ADK's HAPPlatformRunLoop. Reuses the camera's existing GET /snapshot.jpg endpoint
// without initializing any hardware encoder. Fails closed on auth failure, non-JPEG data,
// timeout, or payloads exceeding SNAPSHOT_MAX_BYTES.
#include "snapshot_client.h"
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

#define SNAPSHOT_HDR_MAX 4096u
#define SNAPSHOT_TIMEOUT_MS 3500u

typedef enum {
    SNAP_IDLE = 0,
    SNAP_CONNECTING,
    SNAP_SENDING,
    SNAP_READING,
} snap_state_t;

static struct {
    bool configured;
    struct in_addr host_ip;
    char host_str[32];
    uint16_t port;
    char path[128];
    char user[64];
    char pass[128];

    snap_state_t state;
    int fd;
    HAPPlatformFileHandleRef fh;
    HAPPlatformTimerRef timer;
    snapshot_cb cb;
    void *cb_ctx;

    int attempt; // 0 = initial probe, 1 = authenticated Digest retry
    char realm[128];
    char nonce[128];
    char opaque[128];
    bool use_qop_auth;

    char tx_buf[1024];
    size_t tx_len;
    size_t tx_off;

    uint8_t rx_buf[SNAPSHOT_HDR_MAX + SNAPSHOT_MAX_BYTES + 1];
    size_t rx_len;
    bool hdr_done;
    size_t hdr_len;
    int http_status;
    bool has_content_length;
    size_t content_length;
} sc;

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

static bool valid_http_path(const char *v) {
    if (!v || v[0] != '/' || strlen(v) >= sizeof sc.path)
        return false;
    for (const unsigned char *p = (const unsigned char *)v; *p; ++p) {
        if (*p <= 0x20 || *p >= 0x7f)
            return false;
    }
    return true;
}

static const char *find_ci(const char *hay, const char *needle) {
    size_t nlen = strlen(needle);
    if (!nlen)
        return hay;
    for (const char *p = hay; *p; ++p) {
        if (strncasecmp(p, needle, nlen) == 0)
            return p;
    }
    return NULL;
}

static bool extract_param(const char *line, const char *key, char *out, size_t cap) {
    size_t klen = strlen(key);
    const char *p = line;
    while ((p = find_ci(p, key)) != NULL) {
        bool boundary = (p == line) || !(isalnum((unsigned char)p[-1]) || p[-1] == '_' || p[-1] == '-');
        if (boundary && p[klen] == '=') {
            const char *v = p + klen + 1;
            size_t len = 0;
            if (*v == '"') {
                v++;
                const char *end = strchr(v, '"');
                if (!end) return false;
                len = (size_t)(end - v);
            } else {
                const char *end = v;
                while (*end && *end != ',' && *end != '\r' && *end != '\n' && *end != ' ')
                    end++;
                len = (size_t)(end - v);
            }
            if (len >= cap) len = cap - 1;
            memcpy(out, v, len);
            out[len] = '\0';
            return true;
        }
        p += klen;
    }
    return false;
}

bool snapshot_client_configure(const char *conf_path) {
    memset(&sc, 0, sizeof sc);
    sc.fd = -1;
    if (!conf_path)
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

    sc.port = 80;
    snprintf(sc.path, sizeof sc.path, "/snapshot.jpg");
    bool got_host = false;
    bool got_snap_host = false;
    bool bad_opt = false;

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
                if (!strcmp(k, "host") && !got_snap_host) {
                    if (inet_pton(AF_INET, v, &sc.host_ip) == 1 && is_private_or_loopback(sc.host_ip)) {
                        snprintf(sc.host_str, sizeof sc.host_str, "%s", v);
                        got_host = true;
                    }
                } else if (!strcmp(k, "snapshot_host")) {
                    if (inet_pton(AF_INET, v, &sc.host_ip) == 1 && is_private_or_loopback(sc.host_ip)) {
                        snprintf(sc.host_str, sizeof sc.host_str, "%s", v);
                        got_host = true;
                        got_snap_host = true;
                    } else {
                        bad_opt = true;
                    }
                } else if (!strcmp(k, "snapshot_port")) {
                    char *endp = NULL;
                    long pv = strtol(v, &endp, 10);
                    if (endp && *endp == '\0' && pv >= 1 && pv <= 65535)
                        sc.port = (uint16_t)pv;
                    else
                        bad_opt = true;
                } else if (!strcmp(k, "snapshot_path")) {
                    if (valid_http_path(v))
                        snprintf(sc.path, sizeof sc.path, "%s", v);
                    else
                        bad_opt = true;
                } else if (!strcmp(k, "user") && strlen(v) < sizeof sc.user) {
                    snprintf(sc.user, sizeof sc.user, "%s", v);
                } else if (!strcmp(k, "pass") && strlen(v) < sizeof sc.pass) {
                    snprintf(sc.pass, sizeof sc.pass, "%s", v);
                }
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    HAPRawBufferZero(buf, sizeof buf);

    if (!got_host || bad_opt) {
        HAPRawBufferZero(&sc, sizeof sc);
        sc.fd = -1;
        return false;
    }

    sc.configured = true;
    return true;
}

bool snapshot_client_enabled(void) {
    return sc.configured;
}

static void close_socket(void) {
    if (sc.fh) {
        HAPPlatformFileHandleDeregister(sc.fh);
        sc.fh = 0;
    }
    if (sc.fd >= 0) {
        close(sc.fd);
        sc.fd = -1;
    }
}

static void cancel_timer(void) {
    if (sc.timer) {
        HAPPlatformTimerDeregister(sc.timer);
        sc.timer = 0;
    }
}

static void finish_request(bool ok, const uint8_t *jpeg, size_t len) {
    close_socket();
    cancel_timer();
    snapshot_cb cb = sc.cb;
    void *ctx = sc.cb_ctx;
    sc.cb = NULL;
    sc.cb_ctx = NULL;
    sc.state = SNAP_IDLE;
    if (cb)
        cb(ok, jpeg, len, ctx);
}

static void on_timeout(HAPPlatformTimerRef timer, void *ctx) {
    (void)timer;
    (void)ctx;
    sc.timer = 0;
    if (sc.state != SNAP_IDLE)
        finish_request(false, NULL, 0);
}

static void on_socket_event(HAPPlatformFileHandleRef h, HAPPlatformFileHandleEvent ev, void *ctx);

static void update_interests(void) {
    if (!sc.fh || sc.fd < 0)
        return;
    bool want_write = (sc.state == SNAP_CONNECTING) || (sc.state == SNAP_SENDING && sc.tx_off < sc.tx_len);
    bool want_read = (sc.state == SNAP_READING);
    HAPPlatformFileHandleUpdateInterests(
        sc.fh,
        (HAPPlatformFileHandleEvent){.isReadyForReading = want_read, .isReadyForWriting = want_write},
        on_socket_event, NULL);
}

static bool build_http_request(bool with_auth) {
    char host_hdr[48];
    if (sc.port == 80)
        snprintf(host_hdr, sizeof host_hdr, "%s", sc.host_str);
    else
        snprintf(host_hdr, sizeof host_hdr, "%s:%u", sc.host_str, (unsigned)sc.port);

    char auth_hdr[576];
    auth_hdr[0] = '\0';
    if (with_auth) {
        if (!sc.user[0] || !sc.pass[0] || !sc.realm[0] || !sc.nonce[0])
            return false;
        char tmp[512], ha1[33], ha2[33], resp[33];
        snprintf(tmp, sizeof tmp, "%s:%s:%s", sc.user, sc.realm, sc.pass);
        md5_hex(tmp, ha1);
        snprintf(tmp, sizeof tmp, "GET:%s", sc.path);
        md5_hex(tmp, ha2);

        char opaque_part[160];
        if (sc.opaque[0])
            snprintf(opaque_part, sizeof opaque_part, ", opaque=\"%s\"", sc.opaque);
        else
            opaque_part[0] = '\0';

        if (sc.use_qop_auth) {
            uint8_t rnd[8];
            HAPPlatformRandomNumberFill(rnd, sizeof rnd);
            char cnonce[17];
            static const char hex[] = "0123456789abcdef";
            for (int i = 0; i < 8; ++i) {
                cnonce[2 * i] = hex[rnd[i] >> 4];
                cnonce[2 * i + 1] = hex[rnd[i] & 0x0f];
            }
            cnonce[16] = '\0';
            snprintf(tmp, sizeof tmp, "%s:%s:00000001:%s:auth:%s", ha1, sc.nonce, cnonce, ha2);
            md5_hex(tmp, resp);
            snprintf(auth_hdr, sizeof auth_hdr,
                     "Authorization: Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", "
                     "qop=auth, nc=00000001, cnonce=\"%s\", response=\"%s\"%s\r\n",
                     sc.user, sc.realm, sc.nonce, sc.path, cnonce, resp, opaque_part);
        } else {
            snprintf(tmp, sizeof tmp, "%s:%s:%s", ha1, sc.nonce, ha2);
            md5_hex(tmp, resp);
            snprintf(auth_hdr, sizeof auth_hdr,
                     "Authorization: Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", uri=\"%s\", "
                     "response=\"%s\"%s\r\n",
                     sc.user, sc.realm, sc.nonce, sc.path, resp, opaque_part);
        }
        HAPRawBufferZero(tmp, sizeof tmp);
        HAPRawBufferZero(ha1, sizeof ha1);
    }

    int n = snprintf(sc.tx_buf, sizeof sc.tx_buf,
                     "GET %s HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "%s"
                     "Accept: image/jpeg\r\n"
                     "Connection: close\r\n\r\n",
                     sc.path, host_hdr, auth_hdr);
    HAPRawBufferZero(auth_hdr, sizeof auth_hdr);
    if (n <= 0 || (size_t)n >= sizeof sc.tx_buf)
        return false;
    sc.tx_len = (size_t)n;
    sc.tx_off = 0;
    return true;
}

static bool start_connect(bool with_auth) {
    close_socket();
    sc.rx_len = 0;
    sc.hdr_done = false;
    sc.hdr_len = 0;
    sc.http_status = 0;
    sc.has_content_length = false;
    sc.content_length = 0;

    if (!build_http_request(with_auth))
        return false;

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return false;
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
        close(fd);
        return false;
    }

    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr = sc.host_ip;
    sa.sin_port = htons(sc.port);

    int r = connect(fd, (struct sockaddr *)&sa, sizeof sa);
    if (r < 0 && errno != EINPROGRESS) {
        close(fd);
        return false;
    }

    sc.fd = fd;
    sc.state = (r == 0) ? SNAP_SENDING : SNAP_CONNECTING;
    HAPError err = HAPPlatformFileHandleRegister(
        &sc.fh, sc.fd,
        (HAPPlatformFileHandleEvent){.isReadyForReading = false, .isReadyForWriting = true},
        on_socket_event, NULL);
    if (err != kHAPError_None) {
        close(fd);
        sc.fd = -1;
        sc.state = SNAP_IDLE;
        return false;
    }
    return true;
}

static bool parse_digest_challenge(const char *hdrs) {
    sc.realm[0] = '\0';
    sc.nonce[0] = '\0';
    sc.opaque[0] = '\0';
    sc.use_qop_auth = false;

    const char *p = hdrs;
    while (p && *p) {
        const char *eol = strstr(p, "\r\n");
        size_t llen = eol ? (size_t)(eol - p) : strlen(p);
        if (llen > 17 && strncasecmp(p, "WWW-Authenticate:", 17) == 0) {
            char line[512];
            size_t cp = llen < sizeof(line) - 1 ? llen : sizeof(line) - 1;
            memcpy(line, p, cp);
            line[cp] = '\0';
            const char *dig = find_ci(line + 17, "Digest ");
            if (dig) {
                extract_param(dig, "realm", sc.realm, sizeof sc.realm);
                extract_param(dig, "nonce", sc.nonce, sizeof sc.nonce);
                extract_param(dig, "opaque", sc.opaque, sizeof sc.opaque);
                char qop[64] = "";
                if (extract_param(dig, "qop", qop, sizeof qop)) {
                    // Accept "auth" token (either exact "auth" or in comma-separated list).
                    if (find_ci(qop, "auth") != NULL)
                        sc.use_qop_auth = true;
                }
                if (sc.realm[0] && sc.nonce[0])
                    return true;
            }
        }
        if (!eol) break;
        p = eol + 2;
    }
    return false;
}

static bool parse_response_headers(void) {
    char *hdr_end = strstr((char *)sc.rx_buf, "\r\n\r\n");
    if (!hdr_end) {
        if (sc.rx_len >= SNAPSHOT_HDR_MAX)
            return false;
        return true; // Need more bytes
    }

    sc.hdr_len = (size_t)(hdr_end - (char *)sc.rx_buf) + 4;
    if (sc.hdr_len > SNAPSHOT_HDR_MAX)
        return false;

    // Temporarily NUL-terminate header block for safe string scanning.
    char saved = hdr_end[0];
    hdr_end[0] = '\0';
    const char *hdrs = (const char *)sc.rx_buf;

    // Parse status line: HTTP/1.x NNN
    if (strncasecmp(hdrs, "HTTP/1.", 7) != 0) {
        hdr_end[0] = saved;
        return false;
    }
    const char *sp = strchr(hdrs, ' ');
    if (!sp) {
        hdr_end[0] = saved;
        return false;
    }
    sc.http_status = atoi(sp + 1);

    if (sc.http_status == 401) {
        bool ok = (sc.attempt == 0) && parse_digest_challenge(hdrs);
        hdr_end[0] = saved;
        sc.hdr_done = true;
        return ok;
    }

    if (sc.http_status != 200) {
        hdr_end[0] = saved;
        return false;
    }

    // Scan headers for Content-Length, Content-Type, Transfer-Encoding
    const char *line = strstr(hdrs, "\r\n");
    while (line && line[2]) {
        line += 2;
        const char *eol = strstr(line, "\r\n");
        size_t llen = eol ? (size_t)(eol - line) : strlen(line);
        if (llen >= 15 && strncasecmp(line, "Content-Length:", 15) == 0) {
            const char *v = line + 15;
            while (*v == ' ' || *v == '\t') v++;
            char *endp = NULL;
            unsigned long cl = strtoul(v, &endp, 10);
            if (!endp || (*endp != '\r' && *endp != '\n' && *endp != '\0' && *endp != ' ')) {
                hdr_end[0] = saved;
                return false;
            }
            if (cl == 0 || cl > SNAPSHOT_MAX_BYTES) {
                hdr_end[0] = saved;
                return false;
            }
            sc.has_content_length = true;
            sc.content_length = (size_t)cl;
        } else if (llen >= 13 && strncasecmp(line, "Content-Type:", 13) == 0) {
            char ct[128];
            size_t cp = llen - 13;
            if (cp >= sizeof ct) cp = sizeof(ct) - 1;
            memcpy(ct, line + 13, cp);
            ct[cp] = '\0';
            if (!find_ci(ct, "image/jpeg") && !find_ci(ct, "image/jpg")) {
                hdr_end[0] = saved;
                return false;
            }
        } else if (llen >= 18 && strncasecmp(line, "Transfer-Encoding:", 18) == 0) {
            hdr_end[0] = saved;
            return false; // Chunked encoding not supported; fail closed cleanly
        }
        line = eol;
    }

    hdr_end[0] = saved;
    sc.hdr_done = true;
    return true;
}

static void complete_if_valid_jpeg(size_t body_len) {
    if (body_len < 4 || body_len > SNAPSHOT_MAX_BYTES) {
        finish_request(false, NULL, 0);
        return;
    }
    const uint8_t *jpg = sc.rx_buf + sc.hdr_len;
    if (jpg[0] != 0xff || jpg[1] != 0xd8 || jpg[body_len - 2] != 0xff || jpg[body_len - 1] != 0xd9) {
        finish_request(false, NULL, 0);
        return;
    }
    finish_request(true, jpg, body_len);
}

static void on_socket_event(HAPPlatformFileHandleRef h, HAPPlatformFileHandleEvent ev, void *ctx) {
    (void)h;
    (void)ctx;

    if (sc.state == SNAP_CONNECTING) {
        int soerr = 0;
        socklen_t slen = sizeof soerr;
        if (getsockopt(sc.fd, SOL_SOCKET, SO_ERROR, &soerr, &slen) != 0 || soerr != 0) {
            finish_request(false, NULL, 0);
            return;
        }
        sc.state = SNAP_SENDING;
    }

    if (sc.state == SNAP_SENDING && ev.isReadyForWriting) {
        while (sc.tx_off < sc.tx_len) {
            ssize_t w = send(sc.fd, sc.tx_buf + sc.tx_off, sc.tx_len - sc.tx_off, 0);
            if (w > 0) {
                sc.tx_off += (size_t)w;
            } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                update_interests();
                return;
            } else if (w < 0 && errno == EINTR) {
                continue;
            } else {
                finish_request(false, NULL, 0);
                return;
            }
        }
        HAPRawBufferZero(sc.tx_buf, sizeof sc.tx_buf);
        sc.state = SNAP_READING;
        update_interests();
        return;
    }

    if (sc.state == SNAP_READING && ev.isReadyForReading) {
        for (;;) {
            size_t cap = sc.hdr_done
                             ? (sc.hdr_len + SNAPSHOT_MAX_BYTES + 1)
                             : SNAPSHOT_HDR_MAX;
            if (cap > sizeof(sc.rx_buf) - 1)
                cap = sizeof(sc.rx_buf) - 1;
            if (sc.rx_len >= cap) {
                finish_request(false, NULL, 0);
                return;
            }
            ssize_t r = recv(sc.fd, sc.rx_buf + sc.rx_len, cap - sc.rx_len, 0);
            if (r > 0) {
                sc.rx_len += (size_t)r;
                sc.rx_buf[sc.rx_len] = '\0';

                if (!sc.hdr_done) {
                    if (!parse_response_headers()) {
                        finish_request(false, NULL, 0);
                        return;
                    }
                    if (!sc.hdr_done)
                        continue;

                    if (sc.http_status == 401) {
                        sc.attempt = 1;
                        if (!start_connect(true)) {
                            finish_request(false, NULL, 0);
                        }
                        return;
                    }
                }

                size_t body_len = sc.rx_len - sc.hdr_len;
                if (body_len > SNAPSHOT_MAX_BYTES) {
                    finish_request(false, NULL, 0);
                    return;
                }
                if (sc.has_content_length && body_len >= sc.content_length) {
                    complete_if_valid_jpeg(sc.content_length);
                    return;
                }
            } else if (r == 0) {
                if (!sc.hdr_done || sc.http_status != 200) {
                    finish_request(false, NULL, 0);
                    return;
                }
                size_t body_len = sc.rx_len - sc.hdr_len;
                if (sc.has_content_length && body_len < sc.content_length) {
                    finish_request(false, NULL, 0);
                    return;
                }
                complete_if_valid_jpeg(sc.has_content_length ? sc.content_length : body_len);
                return;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            } else if (errno == EINTR) {
                continue;
            } else {
                finish_request(false, NULL, 0);
                return;
            }
        }
    }
}

bool snapshot_client_fetch(snapshot_cb cb, void *ctx) {
    if (!sc.configured || sc.state != SNAP_IDLE || !cb)
        return false;
    sc.cb = cb;
    sc.cb_ctx = ctx;
    sc.attempt = 0;

    if (HAPPlatformTimerRegister(&sc.timer, HAPPlatformClockGetCurrent() + SNAPSHOT_TIMEOUT_MS,
                                 on_timeout, NULL) != kHAPError_None) {
        sc.cb = NULL;
        sc.cb_ctx = NULL;
        return false;
    }
    if (!start_connect(false)) {
        cancel_timer();
        sc.cb = NULL;
        sc.cb_ctx = NULL;
        return false;
    }
    return true;
}

void snapshot_client_cancel(void) {
    close_socket();
    cancel_timer();
    sc.cb = NULL;
    sc.cb_ctx = NULL;
    sc.state = SNAP_IDLE;
}

void snapshot_client_shutdown(void) {
    snapshot_client_cancel();
    HAPRawBufferZero(&sc, sizeof sc);
    sc.fd = -1;
}
