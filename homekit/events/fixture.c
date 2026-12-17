#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int fixture_close(int fd) {
    (void)fd;
    return 0;
}

static int fixture_getpeername(int fd, struct sockaddr *addr, socklen_t *len) {
    (void)fd;
    (void)addr;
    (void)len;
    return -1;
}

#define close fixture_close
#define getpeername fixture_getpeername
#include "../../nest_onvif/nest_events.c"
#undef getpeername
#undef close

bool onvif_xml_get_tag(const char *xml, const char *local_name, char *out, size_t size) {
    (void)xml;
    (void)local_name;
    (void)out;
    (void)size;
    return false;
}

bool onvif_send_all(int fd, const void *buf, size_t len) {
    (void)fd;
    if (len >= 5 && memcmp(buf, "<?xml", 5) == 0) {
        return fwrite(buf, 1, len, stdout) == len;
    }
    return true;
}

int main(void) {
    notification_t messages[] = {
        {.utc = 1700000000, .initialized = true, .topic = VIDEO_MOTION},
        {.utc = 1700000001, .active = true, .topic = RULE_MOTION},
        {.utc = 1700000001, .active = true, .topic = VIDEO_MOTION},
        {.utc = 1700000001, .active = true, .topic = VIDEO_MOTION},
        {.utc = 1699999999, .active = false, .topic = VIDEO_MOTION},
        {.utc = 1700000002, .active = false, .topic = VIDEO_MOTION},
    };
    subscription_t s = {
        .expires = 60000,
        .count = (unsigned)(sizeof(messages) / sizeof(messages[0])),
        .pull_fd = 99,
        .pull_limit = 8,
    };
    memcpy(s.queue, messages, sizeof(messages));
    respond_to_pull(&s, 0);
    assert(s.count == 0);
    return 0;
}
