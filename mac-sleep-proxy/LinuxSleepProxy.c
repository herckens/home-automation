// Included by mDNSPosix.c to use its private socket and event-loop helpers.
#include <grp.h>
#include <linux/filter.h>
#include <net/ethernet.h>
#include <netpacket/packet.h>
#include <stddef.h>
#include <sys/un.h>
#include "LinuxSleepProxy.h"

enum { WakeEtherType = 0x0842 };
static int proxyPacketFD = -1;
static mDNSv4Addr proxyClientIP;
static mDNSEthAddr proxyClientMAC;

// Abstract sockets need no writable mount and cannot be reached over the network.
#define WAKE_SOCKET_NAME "\0mac-sleep-proxy-v1"
static const struct sockaddr_un wakeSocket = { .sun_family = AF_UNIX, .sun_path = WAKE_SOCKET_NAME };
static const socklen_t wakeSocketLength = offsetof(struct sockaddr_un, sun_path) + sizeof(WAKE_SOCKET_NAME) - 1;
enum { WakeScheduled, NoActiveLease, WakeAccessDenied };

#include "LinuxSleepWebhook.c"

mDNSBool LinuxSleepProxyAllowsIP(mDNSv4Addr address)
{
    return mDNSSameIPv4Address(address, proxyClientIP);
}

mDNSBool LinuxSleepProxyAllowsMAC(const mDNSEthAddr *mac)
{
    return mDNSSameEthAddress(mac, &proxyClientMAC);
}

static void LinuxSleepProxyHandleWake(int fd, void *context)
{
    int client = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (client < 0)
    {
        if (errno != EINTR && errno != EAGAIN) LogMsg("Accepting local wake request: %s", strerror(errno));
        return;
    }
    struct ucred peer;
    socklen_t len = sizeof(peer);
    uint8_t status = WakeAccessDenied;
    if (getsockopt(client, SOL_SOCKET, SO_PEERCRED, &peer, &len) == 0 && peer.uid == 0)
        status = LinuxSleepProxyScheduleWake(context) ? WakeScheduled : NoActiveLease;
    if (send(client, &status, sizeof(status), MSG_NOSIGNAL) < 0)
        LogMsg("Replying to local wake request: %s", strerror(errno));
    close(client);
}

int LinuxSleepProxyWake(void)
{
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0 || connect(fd, (const struct sockaddr *)&wakeSocket, wakeSocketLength) < 0)
    {
        fprintf(stderr, "Connecting to the local Sleep Proxy: %s\n", strerror(errno));
        return EXIT_FAILURE;
    }
    const struct timeval timeout = { .tv_sec = 5 };
    uint8_t status;
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0 ||
        recv(fd, &status, sizeof(status), 0) != sizeof(status))
    {
        fprintf(stderr, "No reply from the local Sleep Proxy\n");
        return EXIT_FAILURE;
    }
    close(fd);
    if (status == WakeScheduled)
    {
        puts("Wi-Fi wake scheduled");
        return EXIT_SUCCESS;
    }
    fprintf(stderr, "%s\n", status == NoActiveLease ? "No active Sleep Proxy lease" : "Wake requires node root");
    return EXIT_FAILURE;
}

static void LinuxSleepProxyReadPacket(int fd, void *context)
{
    mDNS *m = context;
    PosixNetworkInterface *intf = (PosixNetworkInterface *)m->HostInterfaces;
    // Apple expects the network layer, 14 bytes into the frame, to be aligned.
    union { uint32_t align; uint8_t bytes[258]; } buffer;
    uint8_t *frame = buffer.bytes + 2;
    ssize_t size = recv(fd, frame, sizeof(buffer.bytes) - 2, 0);
    if (size < 0)
    {
        if (errno != EINTR && errno != EAGAIN)
        {
            LogMsg("Reading LAN packets: %s", strerror(errno));
            exit(EXIT_FAILURE);
        }
        return;
    }
    if (intf && size >= ETH_HLEN)
        mDNSCoreReceiveRawPacket(m, frame, frame + size, intf->coreIntf.InterfaceID);
}

void mDNSPlatformSendRawPacket(const void *msg, const mDNSu8 *end, mDNSInterfaceID interfaceID)
{
    const PosixNetworkInterface *intf = (const PosixNetworkInterface *)interfaceID;
    const uint8_t *frame = msg;
    if (proxyPacketFD < 0 || !intf || end - frame < ETH_HLEN) return;

    // Darwin's BPF fills in the source MAC; Linux AF_PACKET does not.
    uint8_t header[ETH_HLEN];
    memcpy(header, frame, sizeof(header));
    memcpy(header + ETH_ALEN, intf->coreIntf.MAC.b, ETH_ALEN);
    struct iovec iov[] = {
        { header, sizeof(header) },
        { (void *)(frame + ETH_HLEN), (size_t)(end - frame - ETH_HLEN) },
    };
    struct sockaddr_ll dst = {
        .sll_family = AF_PACKET, .sll_ifindex = intf->index, .sll_halen = ETH_ALEN,
    };
    memcpy(dst.sll_addr, header, ETH_ALEN);
    memcpy(&dst.sll_protocol, header + 2 * ETH_ALEN, sizeof(dst.sll_protocol));
    struct msghdr packet = { .msg_name = &dst, .msg_namelen = sizeof(dst), .msg_iov = iov, .msg_iovlen = 2 };
    if (sendmsg(proxyPacketFD, &packet, 0) < 0)
        LogMsg("Sending LAN packet on %s: %s", intf->intfName, strerror(errno));
    else if (dst.sll_protocol == htons(WakeEtherType) && !(header[0] & 1))
        LogMsg("Sent unicast Wi-Fi wake frame on %s", intf->intfName);
}

static int LinuxSleepProxyOpenPacketSocket(int ifindex)
{
    uint32_t client = ntohl(proxyClientIP.NotAnInteger);
    // Accept IPv4 packets to the client and ARP involving the client.
    struct sock_filter instructions[] = {
        BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 12),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, ETH_P_ARP, 3, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, ETH_P_IP, 0, 7),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 30),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, client, 4, 5),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 28),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, client, 2, 0),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, 38),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, client, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, 256),
        BPF_STMT(BPF_RET | BPF_K, 0),
    };
    struct sock_fprog filter = {
        .len = sizeof(instructions) / sizeof(instructions[0]), .filter = instructions,
    };
    struct sockaddr_ll lan = {
        .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL), .sll_ifindex = ifindex,
    };
    int fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return -1;
    if (setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &filter, sizeof(filter)) < 0 ||
        setsockopt(fd, SOL_SOCKET, SO_LOCK_FILTER, &kOn, sizeof(kOn)) < 0 ||
        bind(fd, (struct sockaddr *)&lan, sizeof(lan)) < 0)
    {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

mStatus LinuxSleepProxyStart(mDNS *m)
{
    const char *ip = getenv("SLEEP_PROXY_CLIENT_IPV4");
    const char *mac = getenv("SLEEP_PROXY_CLIENT_MAC");
    unsigned char *bytes = proxyClientMAC.b;
    char trailing;
    if (!ip || inet_pton(AF_INET, ip, proxyClientIP.b) != 1 ||
        !mac || strlen(mac) != 17 ||
        strspn(mac, "0123456789abcdefABCDEF:") != 17 ||
        sscanf(mac, "%2hhx:%2hhx:%2hhx:%2hhx:%2hhx:%2hhx%c", &bytes[0], &bytes[1],
            &bytes[2], &bytes[3], &bytes[4], &bytes[5], &trailing) != 6 ||
        (bytes[0] & 1) || mDNSSameEthAddress(&proxyClientMAC, &zeroEthAddr))
    {
        LogMsg("Set SLEEP_PROXY_CLIENT_IPV4 and SLEEP_PROXY_CLIENT_MAC to the Mac's Wi-Fi addresses");
        return mStatus_BadParamErr;
    }

    PosixNetworkInterface *intf = (PosixNetworkInterface *)m->HostInterfaces;
    if (!intf || mDNSSameEthAddress(&intf->coreIntf.MAC, &zeroEthAddr))
    {
        LogMsg("SLEEP_PROXY_INTERFACE must name an active Ethernet interface with IPv4");
        return mStatus_BadInterfaceErr;
    }

    mDNSv4Addr addr = intf->coreIntf.ip.ip.v4;
    mDNSu32 mask = intf->coreIntf.mask.ip.v4.NotAnInteger;
    mDNSu32 client = proxyClientIP.NotAnInteger;
    if (client == addr.NotAnInteger || (client & mask) != (addr.NotAnInteger & mask) ||
        !(client & ~mask) || (client & ~mask) == ~mask)
    {
        LogMsg("Client IPv4 must be a different host on the configured Ethernet subnet");
        return mStatus_BadParamErr;
    }

    proxyPacketFD = LinuxSleepProxyOpenPacketSocket(intf->index);
    if (proxyPacketFD < 0)
    {
        LogMsg("Opening AF_PACKET socket on %s: %s", intf->intfName, strerror(errno));
        return mStatus_UnknownErr;
    }
    mStatus result = mDNSPosixAddFDToEventLoop(proxyPacketFD, LinuxSleepProxyReadPacket, m);
    if (result != mStatus_NoError) return result;

    // Keep cached Bonjour SRV records usable across pod restarts.
    struct sockaddr_in local = {
        .sin_family = AF_INET, .sin_port = htons(62453), .sin_addr.s_addr = addr.NotAnInteger,
    };
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP);
    if (fd < 0 || SetupIPv4Socket(fd) ||
        setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, intf->intfName, strlen(intf->intfName) + 1) < 0 ||
        bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0)
    {
        LogMsg("Binding Sleep Proxy registration socket on %s: %s", intf->intfName, strerror(errno));
        return mStatus_UnknownErr;
    }
    mDNSIPPort port = { .NotAnInteger = local.sin_port };
    m->SPSSocket = mDNSPlatformUDPSocket(port);
    if (!m->SPSSocket) return mStatus_NoMemoryErr;
    m->SPSSocket->events.fd = fd;
    requestReadEvents(&m->SPSSocket->events, "SleepProxyUDP", UDPReadCallback, m->SPSSocket);

    int wakeFD = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (wakeFD < 0 || bind(wakeFD, (const struct sockaddr *)&wakeSocket, wakeSocketLength) < 0 ||
        listen(wakeFD, 4) < 0)
    {
        LogMsg("Opening local wake socket: %s", strerror(errno));
        return mStatus_UnknownErr;
    }
    result = mDNSPosixAddFDToEventLoop(wakeFD, LinuxSleepProxyHandleWake, m);
    if (result != mStatus_NoError) return result;

    if (setgroups(0, NULL) < 0 || setgid(65534) < 0 || setuid(65534) < 0)
    {
        LogMsg("Dropping startup privileges: %s", strerror(errno));
        return mStatus_UnknownErr;
    }
    result = LinuxSleepWebhookStart(m, addr);
    if (result != mStatus_NoError) return result;

    mDNS_Lock(m);
    mDNSCoreBeSleepProxyServer_internal(m, 70, 80, 90, 99, 0);
    mDNS_Unlock(m);
    LogMsg("Sleep Proxy listening on %s UDP port %d", intf->intfName, ntohs(local.sin_port));
    return mStatus_NoError;
}
