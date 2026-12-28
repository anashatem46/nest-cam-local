#pragma once
#include "HAP.h"
#include <netinet/in.h>
extern char native_serial[13];
extern char native_name[32];
extern uint16_t native_port;
extern struct in_addr bind_ip;
extern const char *native_rtsp_conf;
extern const char *native_motion_file;
extern const char *native_nv_status_file;
extern uint32_t native_motion_debounce_ms;
extern uint32_t native_motion_hold_ms;
extern uint32_t native_motion_cooldown_ms;
extern bool native_half_duplex_talk;
extern bool native_burst_talk;
extern bool native_rtsp_1080p;
extern bool native_audio_16k_only;
extern bool native_resource_guard;
extern bool native_has_dvr_ip;
extern struct in_addr native_dvr_ip;
extern const char *native_guard_proc;
extern uint32_t native_guard_interval_ms;
extern uint32_t native_guard_cooldown_ms;
void native_open(int argc, char **argv);
void native_setup(HAPPlatformKeyValueStoreRef store);
void native_watch(HAPAccessoryServerRef *server);
