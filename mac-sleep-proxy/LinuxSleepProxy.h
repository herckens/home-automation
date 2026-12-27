#ifndef LINUX_SLEEP_PROXY_H
#define LINUX_SLEEP_PROXY_H

#include "mDNSEmbeddedAPI.h"

mStatus LinuxSleepProxyStart(mDNS *m);
void LinuxSleepProxyStopWebhook(void);
int LinuxSleepProxyWake(void);
mDNSBool LinuxSleepProxyScheduleWake(mDNS *m);
mDNSBool LinuxSleepProxyAllowsIP(mDNSv4Addr address);
mDNSBool LinuxSleepProxyAllowsMAC(const mDNSEthAddr *mac);

#endif
