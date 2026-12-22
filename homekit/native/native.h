#pragma once
#include "HAP.h"
extern char native_serial[13];
void native_open(int argc, char **argv);
void native_setup(HAPPlatformKeyValueStoreRef store);
void native_watch(HAPAccessoryServerRef *server);
