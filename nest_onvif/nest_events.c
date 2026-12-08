#include "nest_events.h"
#include "../nest_rtsp/nest_motion.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/times.h>
#include <time.h>
#include <unistd.h>

#define MAX_PULL_POINTS 8
#define MAX_PUSH_SUBS 8
#define MAX_SUBSCRIPTIONS (MAX_PULL_POINTS + MAX_PUSH_SUBS)
#define MAX_TRUSTED_PEERS 8
#define EVENT_QUEUE_SIZE 16
#define POLL_MS 125
#define DEFAULT_LEASE_SEC 300
#define MAX_LEASE_SEC 3600
#define MAX_PULL_SEC 60
#define PUSH_CONNECT_MS 1500
#define PUSH_IO_MS 1500
#define MAX_PUSH_RETRIES 2
#define PUSH_BATCH_LIMIT 4
#define PUSH_BUF_SIZE 6144
#define EVENT_ACTION EVENTS_NS "/EventPortType/"
#define PULL_ACTION EVENTS_NS "/PullPointSubscription/"
#define PUSH_ACTION "http://docs.oasis-open.org/wsn/bw-2/NotificationProducer/"
#define WSN_ACTION "http://docs.oasis-open.org/wsn/bw-2/SubscriptionManager/"
#define NOTIFY_ACTION "http://docs.oasis-open.org/wsn/bw-2/NotificationConsumer/Notify"
#define RULE_TOPIC "RuleEngine/CellMotionDetector/Motion"
#define ALARM_TOPIC "VideoSource/MotionAlarm"
#define CONCRETE "http://docs.oasis-open.org/wsn/t-1/TopicExpression/Concrete"
#define CONCRETE_SET "http://www.onvif.org/ver10/tev/topicExpression/ConcreteSet"
#define ITEM_FILTER "http://www.onvif.org/ver10/tev/messageContentFilter/ItemFilter"

typedef enum { RULE_MOTION, VIDEO_MOTION, TOPIC_COUNT } motion_topic_t;
typedef enum { PUSH_IDLE, PUSH_CONNECTING, PUSH_SENDING, PUSH_READING } push_state_t;
#define EVENT_MASK(topic, active) (1u << ((topic) * 2 + (active)))
#define ALL_EVENTS ((1u << (TOPIC_COUNT * 2)) - 1)

typedef struct {
    time_t utc;
    bool active;
    bool initialized;
    motion_topic_t topic;
} notification_t;

typedef struct {
    bool in_use;
    push_state_t state;
    int fd;
    uint32_t deadline;
    uint32_t retry_after;
    unsigned retries;
    unsigned unacked;
    struct in_addr addr;
    uint16_t port;
    char path[192];
    char callback_url[256];
    char base_url[96];
    char peer_ip[INET_ADDRSTRLEN];
    char tx_buf[PUSH_BUF_SIZE];
    size_t tx_len;
    size_t tx_sent;
    char rx_buf[256];
    size_t rx_len;
} push_delivery_t;

typedef struct {
    char id[33];
    bool is_push;
    uint32_t expires;
    unsigned event_filter;
    notification_t queue[EVENT_QUEUE_SIZE];
    unsigned first;
    unsigned count;
    int pull_fd;
    uint32_t pull_deadline;
    unsigned pull_limit;
    char relates_to[192];
    push_delivery_t *push;
} subscription_t;

static subscription_t subscriptions[MAX_SUBSCRIPTIONS];
static push_delivery_t push_pool[MAX_PUSH_SUBS];
static struct in_addr trusted_peers[MAX_TRUSTED_PEERS];
static unsigned trusted_peer_count;
static char motion_state_path[256] = NEST_MOTION_PATH;
static bool motion_active;
static uint32_t next_sample;
static bool have_sample_time;

void events_set_trusted_peers(const char *csv) {
    trusted_peer_count = 0;
    if (!csv || !csv[0]) return;
    char copy[256];
    snprintf(copy, sizeof(copy), "%s", csv);
    for (char *tok = strtok(copy, ", \t\r\n"); tok && trusted_peer_count < MAX_TRUSTED_PEERS;
         tok = strtok(NULL, ", \t\r\n")) {
        struct in_addr addr;
        if (inet_pton(AF_INET, tok, &addr) == 1)
            trusted_peers[trusted_peer_count++] = addr;
    }
}

void events_set_motion_path(const char *path) {
    if (path && path[0]) snprintf(motion_state_path, sizeof(motion_state_path), "%s", path);
    else snprintf(motion_state_path, sizeof(motion_state_path), "%s", NEST_MOTION_PATH);
    have_sample_time = false;
}

static uint32_t monotonic_ms(void) {
    static long hz;
    if (!hz) {
        hz = sysconf(_SC_CLK_TCK);
        if (hz <= 0) hz = 100;
    }
    struct tms cpu;
    return (uint32_t)((uint64_t)(uint32_t)times(&cpu) * 1000 / (unsigned long)hz);
}

static bool reached(uint32_t now, uint32_t deadline) {
    return (int32_t)(now - deadline) >= 0;
}

static void utc_format(time_t value, char buf[32]) {
    struct tm utc;
    gmtime_r(&value, &utc);
    strftime(buf, 32, "%Y-%m-%dT%H:%M:%SZ", &utc);
}

static void lease_times(const subscription_t *s, uint32_t now, char current[32],
                        char expiration[32]) {
    time_t wall = onvif_now();
    unsigned remaining = reached(now, s->expires) ? 0 : s->expires - now;
    utc_format(wall, current);
    utc_format(wall + (remaining + 999) / 1000, expiration);
}

/* printf callers pass fixed XML and bounded, XML-safe values. */
static bool event_reply(int fd, const char *action, const char *relates_to,
                        const char *body, bool fault) {
    static char xml[12800];
    int n = snprintf(xml, sizeof(xml),
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\""
        " xmlns:wsa=\"http://www.w3.org/2005/08/addressing\""
        " xmlns:tev=\"" EVENTS_NS "\""
        " xmlns:wsnt=\"http://docs.oasis-open.org/wsn/b-2\""
        " xmlns:wsrf-r=\"http://docs.oasis-open.org/wsrf/r-2\""
        " xmlns:wstop=\"http://docs.oasis-open.org/wsn/t-1\""
        " xmlns:tns1=\"http://www.onvif.org/ver10/topics\""
        " xmlns:tt=\"http://www.onvif.org/ver10/schema\""
        " xmlns:xs=\"http://www.w3.org/2001/XMLSchema\""
        " xmlns:ter=\"http://www.onvif.org/ver10/error\">"
        "<s:Header><wsa:Action>%s</wsa:Action>%s%s%s</s:Header>"
        "<s:Body>%s</s:Body></s:Envelope>",
        action, *relates_to ? "<wsa:RelatesTo>" : "", relates_to,
        *relates_to ? "</wsa:RelatesTo>" : "", body);
    if (n < 0 || (size_t)n >= sizeof(xml)) return false;
    char header[384];
    int hn = snprintf(header, sizeof(header),
        "HTTP/1.1 %s\r\nContent-Type: application/soap+xml; charset=utf-8; action=\"%s\"\r\n"
        "Content-Length: %d\r\nConnection: close\r\n\r\n",
        fault ? "500 Internal Server Error" : "200 OK", action, n);
    return hn > 0 && (size_t)hn < sizeof(header) &&
           onvif_send_all(fd, header, (size_t)hn) && onvif_send_all(fd, xml, (size_t)n);
}

static void event_fault(int fd, const char *id, const char *code, const char *reason) {
    char body[640];
    snprintf(body, sizeof(body),
        "<s:Fault><s:Code><s:Value>s:Sender</s:Value>"
        "<s:Subcode><s:Value>%s</s:Value></s:Subcode></s:Code>"
        "<s:Reason><s:Text xml:lang=\"en\">%s</s:Text></s:Reason></s:Fault>",
        code, reason);
    event_reply(fd, "http://www.w3.org/2005/08/addressing/fault", id, body, true);
}

static void enqueue(subscription_t *s, notification_t notification) {
    for (unsigned topic = 0; topic < TOPIC_COUNT; topic++) {
        if (!(s->event_filter & EVENT_MASK(topic, notification.active))) continue;
        if (s->count == EVENT_QUEUE_SIZE) {
            s->first = (s->first + 1) % EVENT_QUEUE_SIZE;
            s->count--;
        }
        notification.topic = (motion_topic_t)topic;
        s->queue[(s->first + s->count) % EVENT_QUEUE_SIZE] = notification;
        s->count++;
    }
}

static void read_motion(void) {
    int value = 0;
    long wall = 0;
    FILE *f = fopen(motion_state_path, "r");
    if (f) {
        if (fscanf(f, "%d %ld", &value, &wall) != 2) value = 0;
        fclose(f);
    }
    bool active = value == 1;
    if (active == motion_active) return;
    motion_active = active;
    time_t now_wall = onvif_now();
    notification_t event = {.utc = (wall > 0 && wall > 1000000000L) ? (time_t)wall : now_wall,
                            .active = active};
    if (wall > 0 && now_wall > wall + 86400L) event.utc = now_wall;
    for (unsigned i = 0; i < MAX_SUBSCRIPTIONS; i++) {
        if (subscriptions[i].id[0]) enqueue(&subscriptions[i], event);
    }
}

#define RULE_ITEMS \
    "<tt:SimpleItem Name=\"VideoSourceConfigurationToken\" Value=\"" MOTION_SOURCE_TOKEN "\"/>" \
    "<tt:SimpleItem Name=\"VideoAnalyticsConfigurationToken\" Value=\"" MOTION_ANALYTICS_TOKEN "\"/>" \
    "<tt:SimpleItem Name=\"Rule\" Value=\"" MOTION_RULE "\"/>"
#define ALARM_ITEMS "<tt:SimpleItem Name=\"Source\" Value=\"" MOTION_VIDEO_TOKEN "\"/>"

static int format_notification_message(char *dst, size_t dst_max, const subscription_t *s,
                                       const notification_t *message, bool include_refs) {
    char utc[32];
    utc_format(message->utc, utc);
    bool alarm = message->topic == VIDEO_MOTION;
    char sub_ref[256] = "", prod_ref[224] = "";
    if (include_refs && s->push) {
        snprintf(sub_ref, sizeof(sub_ref),
                 "<wsnt:SubscriptionReference><wsa:Address>%s" EVENTS_PATH "/%s</wsa:Address>"
                 "</wsnt:SubscriptionReference>",
                 s->push->base_url, s->id);
        snprintf(prod_ref, sizeof(prod_ref),
                 "<wsnt:ProducerReference><wsa:Address>%s" EVENTS_PATH "</wsa:Address>"
                 "</wsnt:ProducerReference>",
                 s->push->base_url);
    }
    return snprintf(dst, dst_max,
        "<wsnt:NotificationMessage>%s"
        "<wsnt:Topic Dialect=\"" CONCRETE_SET "\">tns1:%s</wsnt:Topic>%s"
        "<wsnt:Message><tt:Message UtcTime=\"%s\" PropertyOperation=\"%s\">"
        "<tt:Source>%s</tt:Source><tt:Data><tt:SimpleItem Name=\"%s\" Value=\"%s\"/>"
        "</tt:Data></tt:Message></wsnt:Message></wsnt:NotificationMessage>",
        sub_ref, alarm ? ALARM_TOPIC : RULE_TOPIC, prod_ref, utc,
        message->initialized ? "Initialized" : "Changed",
        alarm ? ALARM_ITEMS : RULE_ITEMS, alarm ? "State" : "IsMotion",
        message->active ? "true" : "false");
}

static void respond_to_pull(subscription_t *s, uint32_t now) {
    static char body[10800];
    char current[32], end[32];
    lease_times(s, now, current, end);
    int size = snprintf(body, sizeof(body),
        "<tev:PullMessagesResponse><tev:CurrentTime>%s</tev:CurrentTime>"
        "<tev:TerminationTime>%s</tev:TerminationTime>", current, end);
    unsigned count = s->count < s->pull_limit ? s->count : s->pull_limit;
    for (unsigned i = 0; i < count; i++) {
        const notification_t *message = &s->queue[(s->first + i) % EVENT_QUEUE_SIZE];
        size_t remain = sizeof(body) - (size_t)size;
        size_t tail = sizeof("</tev:PullMessagesResponse>");
        if (remain <= tail) { count = i; break; }
        int added = format_notification_message(body + size, remain - tail, s, message, false);
        if (added < 0 || (size_t)added >= remain - tail) {
            count = i;
            break;
        }
        size += added;
    }
    snprintf(body + size, sizeof(body) - (size_t)size, "</tev:PullMessagesResponse>");
    if (event_reply(s->pull_fd, PULL_ACTION "PullMessagesResponse", s->relates_to, body, false)) {
        struct sockaddr_in peer;
        socklen_t peer_size = sizeof(peer);
        char ip[INET_ADDRSTRLEN] = "";
        if (count && getpeername(s->pull_fd, (struct sockaddr *)&peer, &peer_size) == 0)
            inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
        for (unsigned i = 0; i < count; i++) {
            const notification_t *event = &s->queue[(s->first + i) % EVENT_QUEUE_SIZE];
            if (!event->initialized)
                fprintf(stderr, "[events] Sent %s=%s to %s\n",
                        event->topic == VIDEO_MOTION ? "MotionAlarm" : "IsMotion",
                        event->active ? "true" : "false", ip);
        }
        s->first = (s->first + count) % EVENT_QUEUE_SIZE;
        s->count -= count;
    }
    close(s->pull_fd);
    s->pull_fd = -1;
}

static void push_close_fd(push_delivery_t *p) {
    if (p && p->fd >= 0) {
        close(p->fd);
        p->fd = -1;
    }
    if (p) p->state = PUSH_IDLE;
}

static void push_consume(subscription_t *s, unsigned count) {
    if (count > s->count) count = s->count;
    s->first = (s->first + count) % EVENT_QUEUE_SIZE;
    s->count -= count;
}

static void push_fail(subscription_t *s, uint32_t now, const char *reason) {
    push_delivery_t *p = s->push;
    if (!p) return;
    push_close_fd(p);
    p->retries++;
    if (p->retries <= MAX_PUSH_RETRIES) {
        p->retry_after = now + (p->retries == 1 ? 250u : 1000u);
        return;
    }
    fprintf(stderr, "[events] Push failed (%s) to %s; dropping %u event(s)\n",
            reason, p->callback_url, p->unacked);
    push_consume(s, p->unacked ? p->unacked : 1);
    p->unacked = 0;
    p->retries = 0;
    p->retry_after = now + 2000u;
}

static size_t xml_escape_amp(const char *src, char *dst, size_t dst_max) {
    size_t j = 0;
    for (size_t i = 0; src[i]; i++) {
        if (src[i] == '&') {
            if (j + 5 >= dst_max) break;
            memcpy(dst + j, "&amp;", 5);
            j += 5;
        } else {
            if (j + 1 >= dst_max) break;
            dst[j++] = src[i];
        }
    }
    dst[j] = '\0';
    return j;
}

static bool push_build_notify(subscription_t *s) {
    push_delivery_t *p = s->push;
    if (!p || s->count == 0) return false;
    static char xml[PUSH_BUF_SIZE - 512];
    char escaped_to[320];
    xml_escape_amp(p->callback_url, escaped_to, sizeof(escaped_to));

    int len = snprintf(xml, sizeof(xml),
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\""
        " xmlns:wsa=\"http://www.w3.org/2005/08/addressing\""
        " xmlns:wsnt=\"http://docs.oasis-open.org/wsn/b-2\""
        " xmlns:tns1=\"http://www.onvif.org/ver10/topics\""
        " xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
        "<s:Header>"
        "<wsa:Action>" NOTIFY_ACTION "</wsa:Action>"
        "<wsa:To>%s</wsa:To>"
        "</s:Header>"
        "<s:Body><wsnt:Notify>", escaped_to);
    if (len < 0 || (size_t)len >= sizeof(xml)) return false;

    unsigned count = s->count < PUSH_BATCH_LIMIT ? s->count : PUSH_BATCH_LIMIT;
    unsigned packed = 0;
    const size_t tail = sizeof("</wsnt:Notify></s:Body></s:Envelope>");
    for (unsigned i = 0; i < count; i++) {
        const notification_t *msg = &s->queue[(s->first + i) % EVENT_QUEUE_SIZE];
        size_t remain = sizeof(xml) - (size_t)len;
        if (remain <= tail) break;
        int added = format_notification_message(xml + len, remain - tail, s, msg, true);
        if (added < 0 || (size_t)added >= remain - tail) break;
        len += added;
        packed++;
    }
    if (packed == 0) return false;
    int end_n = snprintf(xml + len, sizeof(xml) - (size_t)len,
                         "</wsnt:Notify></s:Body></s:Envelope>");
    if (end_n < 0 || (size_t)end_n >= sizeof(xml) - (size_t)len) return false;
    len += end_n;

    char host_hdr[48];
    char ip_str[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &p->addr, ip_str, sizeof(ip_str));
    if (p->port == 80) snprintf(host_hdr, sizeof(host_hdr), "%s", ip_str);
    else snprintf(host_hdr, sizeof(host_hdr), "%s:%u", ip_str, (unsigned)p->port);

    int hlen = snprintf(p->tx_buf, sizeof(p->tx_buf),
        "POST %s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "Content-Type: application/soap+xml; charset=utf-8; action=\"" NOTIFY_ACTION "\"\r\n"
        "Content-Length: %d\r\n"
        "Connection: close\r\n\r\n",
        p->path, host_hdr, len);
    if (hlen < 0 || (size_t)hlen + (size_t)len >= sizeof(p->tx_buf)) return false;
    memcpy(p->tx_buf + hlen, xml, (size_t)len);
    p->tx_len = (size_t)hlen + (size_t)len;
    p->tx_sent = 0;
    p->rx_len = 0;
    p->unacked = packed;
    return true;
}

static void push_try_send(subscription_t *s, uint32_t now) {
    push_delivery_t *p = s->push;
    while (p->tx_sent < p->tx_len) {
        ssize_t n = send(p->fd, p->tx_buf + p->tx_sent, p->tx_len - p->tx_sent, 0);
        if (n > 0) {
            p->tx_sent += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        } else {
            push_fail(s, now, "send");
            return;
        }
    }
    p->state = PUSH_READING;
    p->deadline = now + PUSH_IO_MS;
}

static void push_handle_read(subscription_t *s, uint32_t now) {
    push_delivery_t *p = s->push;
    while (p->rx_len + 1 < sizeof(p->rx_buf)) {
        ssize_t n = recv(p->fd, p->rx_buf + p->rx_len, sizeof(p->rx_buf) - 1 - p->rx_len, 0);
        if (n > 0) {
            p->rx_len += (size_t)n;
            p->rx_buf[p->rx_len] = '\0';
            char *eol = strstr(p->rx_buf, "\r\n");
            if (!eol) eol = strchr(p->rx_buf, '\n');
            if (eol) {
                int code = 0;
                if (sscanf(p->rx_buf, "HTTP/%*d.%*d %d", &code) == 1 && code >= 200 && code < 300) {
                    char ip_str[INET_ADDRSTRLEN] = "";
                    inet_ntop(AF_INET, &p->addr, ip_str, sizeof(ip_str));
                    for (unsigned i = 0; i < p->unacked; i++) {
                        const notification_t *ev = &s->queue[(s->first + i) % EVENT_QUEUE_SIZE];
                        if (!ev->initialized)
                            fprintf(stderr, "[events] Pushed %s=%s to %s:%u\n",
                                    ev->topic == VIDEO_MOTION ? "MotionAlarm" : "IsMotion",
                                    ev->active ? "true" : "false", ip_str, (unsigned)p->port);
                    }
                    push_consume(s, p->unacked);
                    p->unacked = 0;
                    p->retries = 0;
                    p->retry_after = 0;
                    push_close_fd(p);
                    return;
                }
                push_fail(s, now, "http status");
                return;
            }
        } else if (n == 0) {
            push_fail(s, now, "eof");
            return;
        } else if (errno == EINTR) {
            continue;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return;
        } else {
            push_fail(s, now, "recv");
            return;
        }
    }
    push_fail(s, now, "response line");
}

static void push_handle_connect(subscription_t *s, uint32_t now) {
    push_delivery_t *p = s->push;
    int err = 0;
    socklen_t len = sizeof(err);
    if (getsockopt(p->fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0 || err != 0) {
        push_fail(s, now, "connect");
        return;
    }
    p->state = PUSH_SENDING;
    p->deadline = now + PUSH_IO_MS;
    push_try_send(s, now);
}

static void push_start(subscription_t *s, uint32_t now) {
    push_delivery_t *p = s->push;
    if (!p || !push_build_notify(s)) return;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0 || fd >= FD_SETSIZE) {
        if (fd >= 0) close(fd);
        push_fail(s, now, "socket");
        return;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fd);
        push_fail(s, now, "nonblock");
        return;
    }
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(p->port);
    dst.sin_addr = p->addr;
    p->fd = fd;
    int rc = connect(fd, (struct sockaddr *)&dst, sizeof(dst));
    if (rc == 0) {
        p->state = PUSH_SENDING;
        p->deadline = now + PUSH_IO_MS;
        push_try_send(s, now);
        if (p->state == PUSH_READING) push_handle_read(s, now);
    } else if (errno == EINPROGRESS) {
        p->state = PUSH_CONNECTING;
        p->deadline = now + PUSH_CONNECT_MS;
    } else {
        push_fail(s, now, "connect");
    }
}

static void expire_subscription(subscription_t *s) {
    if (!s->is_push && s->pull_fd >= 0) {
        event_fault(s->pull_fd, s->relates_to, "wsrf-r:ResourceUnknownFault", "Subscription expired");
        close(s->pull_fd);
        s->pull_fd = -1;
    }
    if (s->is_push && s->push) {
        push_close_fd(s->push);
        memset(s->push, 0, sizeof(*s->push));
        s->push->fd = -1;
        s->push = NULL;
    }
    s->id[0] = '\0';
}

void events_poll(fd_set *rfds, fd_set *wfds, int *max_fd, struct timeval *timeout) {
    uint32_t now = monotonic_ms();
    if (!have_sample_time || reached(now, next_sample)) {
        read_motion();
        next_sample = now + POLL_MS;
        have_sample_time = true;
    }
    unsigned wait = next_sample - now;
    for (unsigned i = 0; i < MAX_SUBSCRIPTIONS; i++) {
        subscription_t *s = &subscriptions[i];
        if (!s->id[0]) continue;
        if (reached(now, s->expires)) {
            expire_subscription(s);
            continue;
        }
        unsigned until_expiry = s->expires - now;
        if (until_expiry < wait) wait = until_expiry;

        if (!s->is_push) {
            if (s->pull_fd >= 0) {
                if (s->count || reached(now, s->pull_deadline)) {
                    respond_to_pull(s, now);
                } else {
                    unsigned until_pull = s->pull_deadline - now;
                    if (until_pull < wait) wait = until_pull;
                    FD_SET(s->pull_fd, rfds);
                    if (s->pull_fd > *max_fd) *max_fd = s->pull_fd;
                }
            }
        } else if (s->push) {
            push_delivery_t *p = s->push;
            if (p->state == PUSH_IDLE && s->count > 0) {
                if (!p->retry_after || reached(now, p->retry_after)) {
                    push_start(s, now);
                } else {
                    unsigned until_retry = p->retry_after - now;
                    if (until_retry < wait) wait = until_retry;
                }
            }
            if (p->state == PUSH_CONNECTING || p->state == PUSH_SENDING) {
                if (reached(now, p->deadline)) {
                    push_fail(s, now, p->state == PUSH_CONNECTING ? "connect timeout" : "send timeout");
                } else {
                    unsigned until_dl = p->deadline - now;
                    if (until_dl < wait) wait = until_dl;
                    if (wfds && p->fd >= 0 && p->fd < FD_SETSIZE) {
                        FD_SET(p->fd, wfds);
                        if (p->fd > *max_fd) *max_fd = p->fd;
                    }
                }
            } else if (p->state == PUSH_READING) {
                if (reached(now, p->deadline)) {
                    push_fail(s, now, "read timeout");
                } else {
                    unsigned until_dl = p->deadline - now;
                    if (until_dl < wait) wait = until_dl;
                    if (rfds && p->fd >= 0 && p->fd < FD_SETSIZE) {
                        FD_SET(p->fd, rfds);
                        if (p->fd > *max_fd) *max_fd = p->fd;
                    }
                }
            }
        }
    }
    timeout->tv_sec = wait / 1000;
    timeout->tv_usec = (wait % 1000) * 1000;
}

void events_io(const fd_set *rfds, const fd_set *wfds) {
    uint32_t now = monotonic_ms();
    for (unsigned i = 0; i < MAX_SUBSCRIPTIONS; i++) {
        subscription_t *s = &subscriptions[i];
        if (!s->id[0]) continue;
        if (!s->is_push) {
            if (s->pull_fd >= 0 && rfds && FD_ISSET(s->pull_fd, rfds)) {
                close(s->pull_fd);
                s->pull_fd = -1;
            }
        } else if (s->push && s->push->fd >= 0) {
            push_delivery_t *p = s->push;
            if (p->state == PUSH_CONNECTING && wfds && FD_ISSET(p->fd, wfds))
                push_handle_connect(s, now);
            else if (p->state == PUSH_SENDING && wfds && FD_ISSET(p->fd, wfds))
                push_try_send(s, now);
            else if (p->state == PUSH_READING && rfds && FD_ISSET(p->fd, rfds))
                push_handle_read(s, now);
        }
    }
}

void events_close(void) {
    for (unsigned i = 0; i < MAX_SUBSCRIPTIONS; i++) {
        subscription_t *s = &subscriptions[i];
        if (!s->id[0]) continue;
        if (!s->is_push && s->pull_fd >= 0) {
            close(s->pull_fd);
            s->pull_fd = -1;
        }
        if (s->is_push && s->push) {
            push_close_fd(s->push);
            memset(s->push, 0, sizeof(*s->push));
            s->push->fd = -1;
            s->push = NULL;
        }
        s->id[0] = '\0';
    }
}

static bool new_id(char id[33]) {
    unsigned char random[16];
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return false;
    ssize_t n = read(fd, random, sizeof(random));
    close(fd);
    if (n != sizeof(random)) return false;
    for (unsigned i = 0; i < sizeof(random); i++) snprintf(id + i * 2, 3, "%02x", random[i]);
    return true;
}

static int duration_ms(const char *text, int max_ms) {
    if (strncmp(text, "PT", 2) != 0 || !text[2]) return -1;
    const char *p = text + 2;
    unsigned total = 0;
    char previous = 0;
    while (*p) {
        if (!isdigit((unsigned char)*p)) return -1;
        char *next;
        unsigned long value = strtoul(p, &next, 10);
        if (value > (unsigned)max_ms) value = (unsigned)max_ms;
        unsigned ms;
        if (*next == 'H' && !previous) {
            ms = 3600000;
        } else if (*next == 'M' && previous != 'M' && previous != 'S') {
            ms = 60000;
        } else if (*next == 'S' && !next[1]) {
            ms = 1000;
        } else if (*next == '.') {
            /* xs:duration permits a fractional seconds component. */
            const char *fraction = next + 1;
            int part = 0, place = 100;
            if (!isdigit((unsigned char)*fraction)) return -1;
            while (isdigit((unsigned char)*fraction)) {
                part += (*fraction++ - '0') * place;
                place /= 10;
            }
            if (strcmp(fraction, "S") != 0) return -1;
            uint64_t result = total + (uint64_t)value * 1000 + (unsigned)part;
            return result > (unsigned)max_ms ? max_ms : (int)result;
        } else {
            return -1;
        }
        uint64_t end = total + (uint64_t)value * ms;
        total = end > (unsigned)max_ms ? (unsigned)max_ms : (unsigned)end;
        previous = *next;
        p = next + 1;
    }
    return (int)total;
}

static int subscription_lease(const char *xml, const char *tag) {
    char value[80];
    if (!onvif_xml_get_tag(xml, tag, value, sizeof(value)) || !value[0])
        return DEFAULT_LEASE_SEC * 1000;
    if (value[0] == 'P') return duration_ms(value, MAX_LEASE_SEC * 1000);

    struct tm utc = {0};
    int year, month, consumed = 0;
    if (sscanf(value, "%4d-%2d-%2dT%2d:%2d:%2d%n", &year, &month, &utc.tm_mday,
               &utc.tm_hour, &utc.tm_min, &utc.tm_sec, &consumed) != 6 ||
        month < 1 || month > 12 || utc.tm_mday < 1 || utc.tm_mday > 31 ||
        utc.tm_hour < 0 || utc.tm_hour > 23 || utc.tm_min < 0 || utc.tm_min > 59 ||
        utc.tm_sec < 0 || utc.tm_sec > 60)
        return -1;
    const char *zone = value + consumed;
    if (*zone == '.') {
        while (isdigit((unsigned char)*++zone)) {}
    }
    if (strcmp(zone, "Z") != 0) return -1;
    utc.tm_year = year - 1900;
    utc.tm_mon = month - 1;
    int64_t seconds = (int64_t)timegm(&utc) - onvif_now();
    if (seconds <= 0) return -1;
    return seconds > MAX_LEASE_SEC ? MAX_LEASE_SEC * 1000 : (int)seconds * 1000;
}

static unsigned filter_topics(char *filter) {
    unsigned mask = 0;
    for (char *item = strtok(filter, "|"); item; item = strtok(NULL, "|")) {
        while (isspace((unsigned char)*item)) item++;
        char *end = item + strlen(item);
        while (end > item && isspace((unsigned char)end[-1])) *--end = '\0';
        char *colon = strchr(item, ':');
        const char *path = colon ? colon + 1 : item;
        if (!strcmp(path, "*")) return ALL_EVENTS;
        if (!strcmp(path, RULE_TOPIC) || !strcmp(path, "RuleEngine//.") ||
            !strcmp(path, "RuleEngine/CellMotionDetector//.") ||
            !strcmp(path, "RuleEngine/CellMotionDetector/*"))
            mask |= EVENT_MASK(RULE_MOTION, false) | EVENT_MASK(RULE_MOTION, true);
        if (!strcmp(path, ALARM_TOPIC) || !strcmp(path, "VideoSource//.") ||
            !strcmp(path, "VideoSource/*"))
            mask |= EVENT_MASK(VIDEO_MOTION, false) | EVENT_MASK(VIDEO_MOTION, true);
    }
    return mask;
}

/* Evaluate the ONVIF ItemFilter XPath subset against the four possible events.
 * Attribute expressions select item rows. boolean() converts them to events. */
static const struct {
    const char *name;
    const char *value;
    unsigned events;
} filter_items[] = {
    {"VideoSourceConfigurationToken", MOTION_SOURCE_TOKEN, EVENT_MASK(RULE_MOTION, 0) | EVENT_MASK(RULE_MOTION, 1)},
    {"VideoAnalyticsConfigurationToken", MOTION_ANALYTICS_TOKEN, EVENT_MASK(RULE_MOTION, 0) | EVENT_MASK(RULE_MOTION, 1)},
    {"Rule", MOTION_RULE, EVENT_MASK(RULE_MOTION, 0) | EVENT_MASK(RULE_MOTION, 1)},
    {"IsMotion", "false", EVENT_MASK(RULE_MOTION, 0)},
    {"IsMotion", "true", EVENT_MASK(RULE_MOTION, 1)},
    {"Source", MOTION_VIDEO_TOKEN, EVENT_MASK(VIDEO_MOTION, 0) | EVENT_MASK(VIDEO_MOTION, 1)},
    {"State", "false", EVENT_MASK(VIDEO_MOTION, 0)},
    {"State", "true", EVENT_MASK(VIDEO_MOTION, 1)},
};

#define FILTER_ITEMS (sizeof(filter_items) / sizeof(filter_items[0]))
#define ALL_ITEMS ((1u << FILTER_ITEMS) - 1)

typedef struct {
    const char *p;
    unsigned depth;
    bool invalid;
} item_parser_t;

static bool take(item_parser_t *parser, const char *token) {
    while (isspace((unsigned char)*parser->p)) parser->p++;
    size_t len = strlen(token);
    if (strncmp(parser->p, token, len) != 0) return false;
    parser->p += len;
    return true;
}

static unsigned parse_filter_or(item_parser_t *parser, bool attribute);

static unsigned parse_filter_comparison(item_parser_t *parser) {
    bool name = take(parser, "@Name");
    if ((!name && !take(parser, "@Value")) || !take(parser, "=")) {
        parser->invalid = true;
        return 0;
    }
    while (isspace((unsigned char)*parser->p)) parser->p++;
    char quote = *parser->p;
    if (quote != '"' && quote != '\'') {
        parser->invalid = true;
        return 0;
    }
    const char *value = ++parser->p;
    const char *end = strchr(value, quote);
    if (!end) {
        parser->invalid = true;
        return 0;
    }
    parser->p = end + 1;
    unsigned matches = 0;
    for (unsigned i = 0; i < FILTER_ITEMS; i++) {
        const char *candidate = name ? filter_items[i].name : filter_items[i].value;
        if (strlen(candidate) == (size_t)(end - value) &&
            memcmp(candidate, value, (size_t)(end - value)) == 0)
            matches |= 1u << i;
    }
    return matches;
}

static unsigned parse_item_path(item_parser_t *parser) {
    bool element = false;
    if (take(parser, "//")) {
        const char *name = parser->p;
        while (*parser->p && (isalnum((unsigned char)*parser->p) || strchr("_-.:", *parser->p))) {
            if (*parser->p == ':') name = parser->p + 1;
            parser->p++;
        }
        size_t len = (size_t)(parser->p - name);
        if (len == 11 && memcmp(name, "ElementItem", len) == 0) element = true;
        else if (len != 10 || memcmp(name, "SimpleItem", len) != 0) parser->invalid = true;
    }
    if (!take(parser, "[")) {
        parser->invalid = true;
        return 0;
    }
    unsigned items = parse_filter_or(parser, true);
    if (!take(parser, "]") || !take(parser, ")")) parser->invalid = true;
    if (element) return 0;  /* The motion properties contain only SimpleItems. */

    unsigned events = 0;
    for (unsigned i = 0; i < FILTER_ITEMS; i++) {
        if (items & (1u << i)) events |= filter_items[i].events;
    }
    return events;
}

static unsigned parse_filter_atom(item_parser_t *parser, bool attribute) {
    if (parser->invalid || parser->depth >= 24) {
        parser->invalid = true;
        return 0;
    }
    bool negate = take(parser, "not");
    unsigned result = 0;
    if (take(parser, "(")) {
        parser->depth++;
        result = parse_filter_or(parser, attribute);
        parser->depth--;
        if (!take(parser, ")")) parser->invalid = true;
        if (negate) result ^= attribute ? ALL_ITEMS : ALL_EVENTS;
    } else if (negate) {
        parser->invalid = true;
    } else if (attribute) {
        result = parse_filter_comparison(parser);
    } else if (take(parser, "boolean") && take(parser, "(")) {
        parser->depth++;
        result = parse_item_path(parser);
        parser->depth--;
    } else {
        parser->invalid = true;
    }
    return result;
}

static unsigned parse_filter_and(item_parser_t *parser, bool attribute) {
    unsigned result = parse_filter_atom(parser, attribute);
    while (!parser->invalid && take(parser, "and"))
        result &= parse_filter_atom(parser, attribute);
    return result;
}

static unsigned parse_filter_or(item_parser_t *parser, bool attribute) {
    unsigned result = parse_filter_and(parser, attribute);
    while (!parser->invalid && take(parser, "or"))
        result |= parse_filter_and(parser, attribute);
    return result;
}

static bool parse_item_filter(char *expression, unsigned *mask) {
    /* The tag reader returns XML text with entities still encoded. */
    static const struct {const char *text; char value;} entities[] = {
        {"&quot;", '"'}, {"&apos;", '\''}, {"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'},
    };
    char *out = expression;
    for (const char *in = expression; *in;) {
        if (*in != '&') {
            *out++ = *in++;
            continue;
        }
        unsigned i = 0;
        for (; i < sizeof(entities) / sizeof(entities[0]); i++) {
            size_t len = strlen(entities[i].text);
            if (strncmp(in, entities[i].text, len) != 0) continue;
            *out++ = entities[i].value;
            in += len;
            break;
        }
        if (i == sizeof(entities) / sizeof(entities[0])) return false;
    }
    *out = '\0';
    item_parser_t parser = {.p = expression};
    *mask = parse_filter_or(&parser, false);
    while (isspace((unsigned char)*parser.p)) parser.p++;
    return !parser.invalid && !*parser.p;
}

static void get_event_properties(int fd, const char *id) {
    static const char properties[] =
        "<tev:GetEventPropertiesResponse>"
        "<tev:TopicNamespaceLocation>http://www.onvif.org/ver10/topics/topicns.xml</tev:TopicNamespaceLocation>"
        "<wsnt:FixedTopicSet>true</wsnt:FixedTopicSet>"
        "<wstop:TopicSet><tns1:RuleEngine><CellMotionDetector><Motion wstop:topic=\"true\">"
        "<tt:MessageDescription IsProperty=\"true\"><tt:Source>"
        "<tt:SimpleItemDescription Name=\"VideoSourceConfigurationToken\" Type=\"tt:ReferenceToken\"/>"
        "<tt:SimpleItemDescription Name=\"VideoAnalyticsConfigurationToken\" Type=\"tt:ReferenceToken\"/>"
        "<tt:SimpleItemDescription Name=\"Rule\" Type=\"xs:string\"/>"
        "</tt:Source><tt:Data><tt:SimpleItemDescription Name=\"IsMotion\" Type=\"xs:boolean\"/>"
        "</tt:Data></tt:MessageDescription></Motion></CellMotionDetector></tns1:RuleEngine>"
        "<tns1:VideoSource><MotionAlarm wstop:topic=\"true\">"
        "<tt:MessageDescription IsProperty=\"true\"><tt:Source>"
        "<tt:SimpleItemDescription Name=\"Source\" Type=\"tt:ReferenceToken\"/>"
        "</tt:Source><tt:Data><tt:SimpleItemDescription Name=\"State\" Type=\"xs:boolean\"/>"
        "</tt:Data></tt:MessageDescription></MotionAlarm></tns1:VideoSource></wstop:TopicSet>"
        "<wsnt:TopicExpressionDialect>" CONCRETE_SET "</wsnt:TopicExpressionDialect>"
        "<wsnt:TopicExpressionDialect>" CONCRETE "</wsnt:TopicExpressionDialect>"
        "<tev:MessageContentFilterDialect>" ITEM_FILTER "</tev:MessageContentFilterDialect>"
        "<tev:MessageContentSchemaLocation>http://www.onvif.org/ver10/schema/onvif.xsd</tev:MessageContentSchemaLocation>"
        "</tev:GetEventPropertiesResponse>";
    event_reply(fd, EVENT_ACTION "GetEventPropertiesResponse", id, properties, false);
}

static bool xml_get_scoped_tag(const char *xml, const char *parent_local,
                               const char *child_local, char *out, size_t out_max) {
    size_t plen = strlen(parent_local);
    const char *p = xml;
    while ((p = strchr(p, '<')) != NULL) {
        p++;
        if (*p == '/' || *p == '?' || *p == '!') continue;
        const char *ts = p;
        while (*p && *p != '>' && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && *p != '/') p++;
        const char *colon = memchr(ts, ':', (size_t)(p - ts));
        const char *lname = colon ? (colon + 1) : ts;
        if ((size_t)(p - lname) != plen || strncasecmp(lname, parent_local, plen) != 0) continue;
        const char *gt = strchr(p, '>');
        if (!gt) return false;
        if (gt > ts && *(gt - 1) == '/') continue;
        const char *inner = gt + 1;
        const char *q = inner;
        while ((q = strchr(q, '<')) != NULL) {
            if (q[1] == '/') {
                const char *cts = q + 2;
                const char *cp = cts;
                while (*cp && *cp != '>' && *cp != ' ' && *cp != '\t' && *cp != '\r' && *cp != '\n') cp++;
                const char *cc = memchr(cts, ':', (size_t)(cp - cts));
                const char *cl = cc ? (cc + 1) : cts;
                if ((size_t)(cp - cl) == plen && strncasecmp(cl, parent_local, plen) == 0) {
                    size_t slen = (size_t)(q - inner);
                    char scope[1024];
                    if (slen >= sizeof(scope)) return false;
                    memcpy(scope, inner, slen);
                    scope[slen] = '\0';
                    return onvif_xml_get_tag(scope, child_local, out, out_max);
                }
            }
            q++;
        }
        return false;
    }
    return false;
}

static uint16_t parse_url_port(const char *base_url) {
    if (!base_url || strncasecmp(base_url, "http://", 7) != 0) return 80;
    const char *p = base_url + 7;
    const char *slash = strchr(p, '/');
    const char *colon = strchr(p, ':');
    if (colon && (!slash || colon < slash)) {
        unsigned long port = strtoul(colon + 1, NULL, 10);
        if (port > 0 && port <= 65535) return (uint16_t)port;
    }
    return 80;
}

static bool ip_in_trusted_list(struct in_addr addr) {
    for (unsigned i = 0; i < trusted_peer_count; i++) {
        if (trusted_peers[i].s_addr == addr.s_addr) return true;
    }
    return false;
}

static bool validate_push_callback(const char *raw_url, const char *peer_ip, const char *base_url,
                                   const char *host_ip, struct in_addr *out_addr,
                                   uint16_t *out_port, char *out_path, size_t out_path_max,
                                   char *out_url, size_t out_url_max) {
    if (!raw_url || !raw_url[0]) return false;
    char unescaped[256];
    size_t ui = 0;
    for (size_t i = 0; raw_url[i]; i++) {
        unsigned char c = (unsigned char)raw_url[i];
        if (c < 0x20 || c == 0x7f || c == ' ' || c == '\t' || c == '<' || c == '>' ||
            c == '"' || c == '\'' || c == '#')
            return false;
        if (c == '&') {
            if (strncmp(raw_url + i, "&amp;", 5) == 0) {
                if (ui + 1 >= sizeof(unescaped)) return false;
                unescaped[ui++] = '&';
                i += 4;
                continue;
            }
            return false;
        }
        if (ui + 1 >= sizeof(unescaped)) return false;
        unescaped[ui++] = (char)c;
    }
    unescaped[ui] = '\0';

    if (strncasecmp(unescaped, "http://", 7) != 0) return false;
    const char *auth_start = unescaped + 7;
    const char *path_start = strchr(auth_start, '/');
    size_t auth_len = path_start ? (size_t)(path_start - auth_start) : strlen(auth_start);
    if (auth_len == 0 || auth_len >= 64) return false;

    char auth[64];
    memcpy(auth, auth_start, auth_len);
    auth[auth_len] = '\0';
    if (strchr(auth, '@') || strchr(auth, '?') || strchr(auth, '[')) return false;

    uint16_t port = 80;
    char *colon = strchr(auth, ':');
    if (colon) {
        *colon++ = '\0';
        if (!isdigit((unsigned char)colon[0])) return false;
        char *pend = NULL;
        unsigned long parsed = strtoul(colon, &pend, 10);
        if (!pend || *pend != '\0' || parsed == 0 || parsed > 65535) return false;
        port = (uint16_t)parsed;
    }

    struct in_addr cb_addr;
    if (inet_pton(AF_INET, auth, &cb_addr) != 1) return false;
    char canon_ip[INET_ADDRSTRLEN];
    if (!inet_ntop(AF_INET, &cb_addr, canon_ip, sizeof(canon_ip)) || strcmp(canon_ip, auth) != 0)
        return false;

    const char *src_path = path_start ? path_start : "/";
    if (strlen(src_path) >= out_path_max) return false;

    uint32_t ip_h = ntohl(cb_addr.s_addr);
    uint8_t b0 = (uint8_t)(ip_h >> 24);
    uint8_t b1 = (uint8_t)((ip_h >> 16) & 0xffu);
    if (b0 == 0 || (b0 == 169 && b1 == 254) || b0 >= 224) return false;

    if (host_ip && host_ip[0]) {
        struct in_addr self_addr;
        if (inet_pton(AF_INET, host_ip, &self_addr) == 1 && cb_addr.s_addr == self_addr.s_addr) {
            if (b0 != 127 || port == parse_url_port(base_url)) return false;
        }
    }

    struct in_addr peer_addr;
    if (!peer_ip || !peer_ip[0] || inet_pton(AF_INET, peer_ip, &peer_addr) != 1) return false;

    if (trusted_peer_count > 0) {
        if (!ip_in_trusted_list(cb_addr)) return false;
        if (cb_addr.s_addr != peer_addr.s_addr && !ip_in_trusted_list(peer_addr)) return false;
    } else {
        bool rfc1918 = (b0 == 10) || (b0 == 172 && b1 >= 16 && b1 <= 31) || (b0 == 192 && b1 == 168);
        if (!rfc1918) return false;
        if (cb_addr.s_addr != peer_addr.s_addr) return false;
    }

    *out_addr = cb_addr;
    *out_port = port;
    snprintf(out_path, out_path_max, "%s", src_path);
    int ulen = (port == 80 && !colon) ?
        snprintf(out_url, out_url_max, "http://%s%s", canon_ip, src_path) :
        snprintf(out_url, out_url_max, "http://%s:%u%s", canon_ip, (unsigned)port, src_path);
    return ulen > 0 && (size_t)ulen < out_url_max;
}

static unsigned count_subscriptions(bool is_push) {
    unsigned n = 0;
    for (unsigned i = 0; i < MAX_SUBSCRIPTIONS; i++) {
        if (subscriptions[i].id[0] && subscriptions[i].is_push == is_push) n++;
    }
    return n;
}

static void create_subscription(int fd, const char *xml, const char *id, const char *base_url,
                                const char *peer_ip, const char *host_ip, uint32_t now,
                                bool is_push) {
    int lease = subscription_lease(xml, "InitialTerminationTime");
    if (lease <= 0) {
        event_fault(fd, id, "wsnt:UnacceptableInitialTerminationTimeFault", "Invalid termination time");
        return;
    }

    struct in_addr cb_addr = {0};
    uint16_t cb_port = 80;
    char cb_path[192] = "/", cb_url[256] = "";
    if (is_push) {
        char raw_url[256] = "";
        if (!xml_get_scoped_tag(xml, "ConsumerReference", "Address", raw_url, sizeof(raw_url)) ||
            !raw_url[0]) {
            event_fault(fd, id, "wsnt:SubscribeCreationFailedFault", "Missing ConsumerReference Address");
            return;
        }
        if (!validate_push_callback(raw_url, peer_ip, base_url, host_ip,
                                    &cb_addr, &cb_port, cb_path, sizeof(cb_path),
                                    cb_url, sizeof(cb_url))) {
            fprintf(stderr, "[events] Rejected Push Subscribe peer=%s callback=%.120s\n",
                    peer_ip ? peer_ip : "", raw_url);
            event_fault(fd, id, "wsnt:SubscribeCreationFailedFault",
                        "Invalid or untrusted ConsumerReference");
            return;
        }
    }

    char filter[1024];
    unsigned topics = ALL_EVENTS;
    if (onvif_xml_get_tag(xml, "TopicExpression", filter, sizeof(filter)) && filter[0])
        topics = filter_topics(filter);
    unsigned items = ALL_EVENTS;
    if (onvif_xml_get_tag(xml, "MessageContent", filter, sizeof(filter)) &&
        (strlen(filter) == sizeof(filter) - 1 || !parse_item_filter(filter, &items))) {
        event_fault(fd, id, "wsnt:InvalidFilterFault", "Invalid ONVIF ItemFilter");
        return;
    }
    read_motion();

    for (unsigned i = 0; i < MAX_SUBSCRIPTIONS; i++) {
        if (subscriptions[i].id[0] && reached(now, subscriptions[i].expires))
            expire_subscription(&subscriptions[i]);
    }

    if (count_subscriptions(is_push) >= (is_push ? MAX_PUSH_SUBS : MAX_PULL_POINTS)) {
        event_fault(fd, id, "wsnt:SubscribeCreationFailedFault",
                    is_push ? "All push subscriptions are in use" : "All pull points are in use");
        return;
    }

    subscription_t *s = NULL;
    for (unsigned i = 0; i < MAX_SUBSCRIPTIONS; i++) {
        if (!subscriptions[i].id[0]) {
            s = &subscriptions[i];
            break;
        }
    }
    push_delivery_t *p = NULL;
    if (is_push) {
        for (unsigned i = 0; i < MAX_PUSH_SUBS; i++) {
            if (!push_pool[i].in_use) {
                p = &push_pool[i];
                break;
            }
        }
    }
    if (!s || (is_push && !p)) {
        event_fault(fd, id, "wsnt:SubscribeCreationFailedFault", "No subscription slots available");
        return;
    }

    memset(s, 0, sizeof(*s));
    if (!new_id(s->id)) {
        event_fault(fd, id, "wsnt:SubscribeCreationFailedFault", "Cannot allocate subscription");
        return;
    }
    s->is_push = is_push;
    s->pull_fd = -1;
    s->event_filter = topics & items;
    s->expires = now + (uint32_t)lease;
    if (is_push) {
        memset(p, 0, sizeof(*p));
        p->in_use = true;
        p->state = PUSH_IDLE;
        p->fd = -1;
        p->addr = cb_addr;
        p->port = cb_port;
        snprintf(p->path, sizeof(p->path), "%s", cb_path);
        snprintf(p->callback_url, sizeof(p->callback_url), "%s", cb_url);
        snprintf(p->base_url, sizeof(p->base_url), "%s", base_url);
        snprintf(p->peer_ip, sizeof(p->peer_ip), "%s", peer_ip ? peer_ip : "");
        s->push = p;
    }
    enqueue(s, (notification_t){.utc = onvif_now(), .active = motion_active, .initialized = true});

    char current[32], end[32], body[768];
    lease_times(s, now, current, end);
    if (is_push) {
        snprintf(body, sizeof(body),
            "<wsnt:SubscribeResponse>"
            "<wsnt:SubscriptionReference><wsa:Address>%s" EVENTS_PATH "/%s</wsa:Address></wsnt:SubscriptionReference>"
            "<wsnt:CurrentTime>%s</wsnt:CurrentTime><wsnt:TerminationTime>%s</wsnt:TerminationTime>"
            "</wsnt:SubscribeResponse>", base_url, s->id, current, end);
    } else {
        snprintf(body, sizeof(body),
            "<tev:CreatePullPointSubscriptionResponse>"
            "<tev:SubscriptionReference><wsa:Address>%s" EVENTS_PATH "/%s</wsa:Address></tev:SubscriptionReference>"
            "<wsnt:CurrentTime>%s</wsnt:CurrentTime><wsnt:TerminationTime>%s</wsnt:TerminationTime>"
            "</tev:CreatePullPointSubscriptionResponse>", base_url, s->id, current, end);
    }
    const char *reply_action = is_push ? PUSH_ACTION "SubscribeResponse" :
                                         EVENT_ACTION "CreatePullPointSubscriptionResponse";
    if (!event_reply(fd, reply_action, id, body, false)) {
        expire_subscription(s);
    } else if (is_push) {
        fprintf(stderr, "[events] Push Subscribe id=%.8s peer=%s -> %s (filter=0x%x)\n",
                s->id, peer_ip ? peer_ip : "", cb_url, s->event_filter);
    }
}

static subscription_t *find_subscription_from_body(const char *xml, uint32_t now) {
    char to_url[256] = "";
    if (!onvif_xml_get_tag(xml, "To", to_url, sizeof(to_url))) return NULL;
    const char *sub_path = strstr(to_url, EVENTS_PATH "/");
    if (!sub_path) return NULL;
    const char *sub_id = sub_path + (sizeof(EVENTS_PATH "/") - 1);
    for (unsigned i = 0; i < MAX_SUBSCRIPTIONS; i++) {
        subscription_t *candidate = &subscriptions[i];
        if (candidate->id[0] && strcmp(sub_id, candidate->id) == 0 &&
            !reached(now, candidate->expires))
            return candidate;
    }
    return NULL;
}

events_result_t events_request(int fd, const char *path, const char *action,
                              const char *xml, const char *base_url,
                              const char *peer_ip, const char *host_ip) {
    size_t path_len = sizeof(EVENTS_PATH) - 1;
    if (strncmp(path, EVENTS_PATH, path_len) != 0 || (path[path_len] && path[path_len] != '/'))
        return EVENTS_UNHANDLED;

    char id[192] = "";
    if (onvif_xml_get_tag(xml, "MessageID", id, sizeof(id)) && strpbrk(id, "<>&\"'"))
        id[0] = '\0';
    uint32_t now = monotonic_ms();
    subscription_t *s = NULL;

    if (!path[path_len] || !path[path_len + 1]) {
        if (strcmp(action, "GetEventProperties") == 0) {
            get_event_properties(fd, id);
            return EVENTS_REPLIED;
        } else if (strcmp(action, "GetServiceCapabilities") == 0) {
            event_reply(fd, EVENT_ACTION "GetServiceCapabilitiesResponse", id,
                "<tev:GetServiceCapabilitiesResponse>" EVENT_CAPABILITIES "</tev:GetServiceCapabilitiesResponse>",
                false);
            return EVENTS_REPLIED;
        } else if (strcmp(action, "CreatePullPointSubscription") == 0) {
            create_subscription(fd, xml, id, base_url, peer_ip, host_ip, now, false);
            return EVENTS_REPLIED;
        } else if (strcmp(action, "Subscribe") == 0) {
            create_subscription(fd, xml, id, base_url, peer_ip, host_ip, now, true);
            return EVENTS_REPLIED;
        } else if (strcmp(action, "Renew") == 0 || strcmp(action, "Unsubscribe") == 0) {
            s = find_subscription_from_body(xml, now);
            if (!s) {
                event_fault(fd, id, "wsrf-r:ResourceUnknownFault", "Unknown or expired subscription");
                return EVENTS_REPLIED;
            }
        } else {
            event_fault(fd, id, "ter:ActionNotSupported", "Unsupported event operation");
            return EVENTS_REPLIED;
        }
    } else {
        for (unsigned i = 0; i < MAX_SUBSCRIPTIONS; i++) {
            subscription_t *candidate = &subscriptions[i];
            if (candidate->id[0] && strcmp(path + path_len + 1, candidate->id) == 0 &&
                !reached(now, candidate->expires)) {
                s = candidate;
                break;
            }
        }
    }

    if (!s) {
        event_fault(fd, id, "wsrf-r:ResourceUnknownFault", "Unknown or expired subscription");
    } else if (s->is_push && s->push && s->push->peer_ip[0] && peer_ip && peer_ip[0] &&
               strcmp(s->push->peer_ip, peer_ip) != 0 &&
               !(trusted_peer_count > 0 && ip_in_trusted_list(s->push->addr))) {
        event_fault(fd, id, "ter:NotAuthorized", "Subscription belongs to another peer");
    } else if (strcmp(action, "PullMessages") == 0) {
        if (s->is_push) {
            event_fault(fd, id, "ter:ActionNotSupported", "PullMessages not supported on push subscription");
            return EVENTS_REPLIED;
        }
        char value[48];
        int timeout = onvif_xml_get_tag(xml, "Timeout", value, sizeof(value)) ?
                      duration_ms(value, MAX_PULL_SEC * 1000) : -1;
        unsigned limit = EVENT_QUEUE_SIZE;
        if (onvif_xml_get_tag(xml, "MessageLimit", value, sizeof(value))) {
            char *end;
            unsigned long requested = strtoul(value, &end, 10);
            limit = !isdigit((unsigned char)value[0]) || *end || !requested ? 0 :
                    requested < limit ? (unsigned)requested : limit;
        }
        if (timeout < 0 || !limit || fd >= FD_SETSIZE) {
            event_fault(fd, id, "ter:InvalidArgVal", "Invalid pull timeout or limit");
        } else if (s->pull_fd >= 0) {
            event_fault(fd, id, "ter:OperationProhibited", "PullMessages already pending");
        } else {
            const struct timeval send_timeout = {0, 250000};
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &send_timeout, sizeof(send_timeout));
            s->pull_fd = fd;
            s->pull_limit = limit;
            s->pull_deadline = now + (uint32_t)timeout;
            snprintf(s->relates_to, sizeof(s->relates_to), "%s", id);
            return EVENTS_PENDING;
        }
    } else if (strcmp(action, "SetSynchronizationPoint") == 0) {
        if (s->is_push) {
            event_fault(fd, id, "ter:ActionNotSupported", "SetSynchronizationPoint not supported on push subscription");
            return EVENTS_REPLIED;
        }
        read_motion();
        enqueue(s, (notification_t){.utc = onvif_now(), .active = motion_active, .initialized = true});
        event_reply(fd, PULL_ACTION "SetSynchronizationPointResponse", id,
                    "<tev:SetSynchronizationPointResponse/>", false);
    } else if (strcmp(action, "Renew") == 0) {
        int lease = subscription_lease(xml, "TerminationTime");
        if (lease <= 0) {
            event_fault(fd, id, "wsnt:UnacceptableTerminationTimeFault", "Invalid termination time");
        } else {
            s->expires = now + (uint32_t)lease;
            char current[32], end[32], body[256];
            lease_times(s, now, current, end);
            snprintf(body, sizeof(body),
                "<wsnt:RenewResponse><wsnt:TerminationTime>%s</wsnt:TerminationTime>"
                "<wsnt:CurrentTime>%s</wsnt:CurrentTime></wsnt:RenewResponse>", end, current);
            event_reply(fd, WSN_ACTION "RenewResponse", id, body, false);
        }
    } else if (strcmp(action, "Unsubscribe") == 0) {
        expire_subscription(s);
        event_reply(fd, WSN_ACTION "UnsubscribeResponse", id, "<wsnt:UnsubscribeResponse/>", false);
    } else {
        event_fault(fd, id, "ter:ActionNotSupported", "Unsupported subscription operation");
    }
    return EVENTS_REPLIED;
}
