#pragma once
#include "HAP.h"
#include <netinet/in.h>
extern char native_serial[13];
extern uint16_t native_port;
extern struct in_addr bind_ip;
void native_open(int argc, char **argv);
void native_setup(HAPPlatformKeyValueStoreRef store);
void native_watch(HAPAccessoryServerRef *server);
