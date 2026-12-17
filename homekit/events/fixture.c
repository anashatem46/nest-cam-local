#include <assert.h>
#include <stdio.h>
#include "../../nest_onvif/nest_events.c"

int main(void) {
    static const char prefix[] =
        "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" "
        "xmlns:tev=\"" EVENTS_NS "\" "
        "xmlns:wsnt=\"http://docs.oasis-open.org/wsn/b-2\" "
        "xmlns:tt=\"http://www.onvif.org/ver10/schema\">"
        "<s:Body><tev:PullMessagesResponse>";
    notification_t messages[] = {
        {.utc = 1700000000, .initialized = true, .topic = VIDEO_MOTION},
        {.utc = 1700000001, .active = true, .topic = RULE_MOTION},
        {.utc = 1700000001, .active = true, .topic = VIDEO_MOTION},
        {.utc = 1700000001, .active = true, .topic = VIDEO_MOTION},
        {.utc = 1699999999, .active = false, .topic = VIDEO_MOTION},
        {.utc = 1700000002, .active = false, .topic = VIDEO_MOTION}
    };
    char buf[1536];
    fputs(prefix, stdout);
    for (size_t i = 0; i < sizeof(messages) / sizeof(messages[0]); i++) {
        int len = format_notification_message(buf, sizeof(buf), NULL, &messages[i], false);
        assert(len > 0 && (size_t)len < sizeof(buf));
        fputs(buf, stdout);
    }
    fputs("</tev:PullMessagesResponse></s:Body></s:Envelope>", stdout);
    return 0;
}
