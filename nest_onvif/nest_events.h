#ifndef NEST_EVENTS_H
#define NEST_EVENTS_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/select.h>
#include <time.h>

#define EVENTS_PATH "/onvif/events_service"
#define EVENTS_NS "http://www.onvif.org/ver10/events/wsdl"
#define EVENT_CAPABILITIES \
    "<tev:Capabilities WSSubscriptionPolicySupport=\"false\"" \
    " WSPausableSubscriptionManagerInterfaceSupport=\"false\" WSPullPointSupport=\"true\"" \
    " MaxPullPoints=\"8\" PersistentNotificationStorage=\"false\"/>"

#define MOTION_VIDEO_TOKEN "VideoSource_1"
#define MOTION_SOURCE_TOKEN "VideoSourceConfig_1"
#define MOTION_ANALYTICS_TOKEN "VideoAnalyticsConfig_1"
#define MOTION_RULE "MotionDetector"

typedef enum { EVENTS_UNHANDLED, EVENTS_REPLIED, EVENTS_PENDING } events_result_t;

bool onvif_xml_get_tag(const char *xml, const char *local_name, char *out, size_t size);
bool onvif_send_all(int fd, const void *buf, size_t len);
time_t onvif_now(void);

void events_set_trusted_peers(const char *csv);
void events_set_motion_path(const char *path);

events_result_t events_request(int fd, const char *path, const char *action,
                              const char *xml, const char *base_url,
                              const char *peer_ip, const char *host_ip);
void events_poll(fd_set *rfds, fd_set *wfds, int *max_fd, struct timeval *timeout);
void events_io(const fd_set *rfds, const fd_set *wfds);
void events_close(void);

#endif
