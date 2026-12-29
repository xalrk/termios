#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef __APPLE__
#include <net/if_dl.h>
#else
#include <netpacket/packet.h>
#endif
#include "kernel/calls.h"
#include "fs/netif.h"
#include "fs/sock.h"

#define SIOCGIFNAME_ 0x8910
#define SIOCGIFCONF_ 0x8912
#define SIOCGIFFLAGS_ 0x8913
#define SIOCSIFFLAGS_ 0x8914
#define SIOCGIFADDR_ 0x8915
#define SIOCGIFDSTADDR_ 0x8917
#define SIOCGIFBRDADDR_ 0x8919
#define SIOCGIFNETMASK_ 0x891b
#define SIOCGIFMETRIC_ 0x891d
#define SIOCGIFMTU_ 0x8921
#define SIOCGIFHWADDR_ 0x8927
#define SIOCGIFINDEX_ 0x8933
#define SIOCGIFTXQLEN_ 0x8942

struct sockaddr_in_ {
    uint16_t family;
    uint16_t port;
    uint32_t addr;
    char zero[8];
};

struct ifreq_ {
    char name[16];
    union {
        struct sockaddr_in_ addr;
        struct {
            uint16_t family;
            uint8_t data[14];
        } hwaddr;
        int16_t flags;
        int32_t value;
#ifdef GUEST_ARM64
        char pad[24];
#else
        char pad[16];
#endif
    };
};

struct ifconf_ {
    int32_t len;
    addr_t buf;
};

ssize_t netif_ioctl_size(int cmd) {
    switch (cmd) {
        case SIOCGIFCONF_:
            return sizeof(struct ifconf_);
        case SIOCGIFNAME_: case SIOCGIFFLAGS_: case SIOCSIFFLAGS_: case SIOCGIFADDR_:
        case SIOCGIFDSTADDR_: case SIOCGIFBRDADDR_: case SIOCGIFNETMASK_: case SIOCGIFMETRIC_:
        case SIOCGIFMTU_: case SIOCGIFHWADDR_: case SIOCGIFINDEX_: case SIOCGIFTXQLEN_:
            return sizeof(struct ifreq_);
    }
    return -1;
}

static struct sockaddr_in_ in_from_host(const struct sockaddr *sa) {
    struct sockaddr_in_ addr = {.family = AF_INET_};
    if (sa != NULL)
        addr.addr = ((const struct sockaddr_in *) sa)->sin_addr.s_addr;
    return addr;
}

// Interfaces with an IPv4 address, one entry for each address.
static int netif_conf(struct ifconf_ *conf) {
    struct ifaddrs *all;
    if (getifaddrs(&all) < 0)
        return errno_map();
    size_t used = 0;
    int err = 0;
    for (struct ifaddrs *ifa = all; ifa != NULL; ifa = ifa->ifa_next) {
        if (ifa->ifa_addr == NULL || ifa->ifa_addr->sa_family != AF_INET)
            continue;
        struct ifreq_ req = {0};
        strncpy(req.name, ifa->ifa_name, sizeof(req.name) - 1);
        req.addr = in_from_host(ifa->ifa_addr);
        // Without a buffer the length needed is reported.
        if (conf->buf != 0) {
            if (conf->len < 0 || used + sizeof(req) > (size_t) conf->len)
                break;
            if (user_put(conf->buf + used, req)) {
                err = _EFAULT;
                break;
            }
        }
        used += sizeof(req);
    }
    freeifaddrs(all);
    conf->len = (int32_t) used;
    return err;
}

static int16_t netif_flags(unsigned host) {
    int16_t flags = 0;
    if (host & IFF_UP) flags |= 0x1;
    if (host & IFF_BROADCAST) flags |= 0x2;
    if (host & IFF_LOOPBACK) flags |= 0x8;
    if (host & IFF_POINTOPOINT) flags |= 0x10;
    if (host & IFF_RUNNING) flags |= 0x40;
    if (host & IFF_NOARP) flags |= 0x80;
    if (host & IFF_PROMISC) flags |= 0x100;
    if (host & IFF_ALLMULTI) flags |= 0x200;
    if (host & IFF_MULTICAST) flags |= 0x1000;
    return flags;
}

static int netif_from_addrs(int cmd, struct ifreq_ *req, const char *name) {
    struct ifaddrs *all;
    if (getifaddrs(&all) < 0)
        return errno_map();
    bool link = cmd == SIOCGIFHWADDR_;
    bool wants_in = cmd == SIOCGIFADDR_ || cmd == SIOCGIFDSTADDR_ || cmd == SIOCGIFBRDADDR_ || cmd == SIOCGIFNETMASK_;
    int err = wants_in ? _EADDRNOTAVAIL : 0;
    if (link) {
        memset(&req->hwaddr, 0, sizeof(req->hwaddr));
        req->hwaddr.family = 1; // ARPHRD_ETHER
    }
    for (struct ifaddrs *ifa = all; ifa != NULL; ifa = ifa->ifa_next) {
        if (strcmp(ifa->ifa_name, name) != 0)
            continue;
        if (link) {
            if (ifa->ifa_flags & IFF_LOOPBACK)
                req->hwaddr.family = 772; // ARPHRD_LOOPBACK
            if (ifa->ifa_addr == NULL)
                continue;
#ifdef __APPLE__
            if (ifa->ifa_addr->sa_family == AF_LINK) {
                const struct sockaddr_dl *dl = (const void *) ifa->ifa_addr;
                if (dl->sdl_alen == 6)
                    memcpy(req->hwaddr.data, LLADDR(dl), 6);
                break;
            }
#else
            if (ifa->ifa_addr->sa_family == AF_PACKET) {
                const struct sockaddr_ll *ll = (const void *) ifa->ifa_addr;
                req->hwaddr.family = ll->sll_hatype;
                if (ll->sll_halen <= sizeof(ll->sll_addr))
                    memcpy(req->hwaddr.data, ll->sll_addr, ll->sll_halen);
                break;
            }
#endif
            continue;
        }
        if (!wants_in) {
            req->flags = netif_flags(ifa->ifa_flags);
            break;
        }
        if (ifa->ifa_addr == NULL || ifa->ifa_addr->sa_family != AF_INET)
            continue;
        const struct sockaddr *sa = ifa->ifa_addr;
        if (cmd == SIOCGIFNETMASK_)
            sa = ifa->ifa_netmask;
        else if (cmd == SIOCGIFBRDADDR_)
            sa = ifa->ifa_flags & IFF_BROADCAST ? ifa->ifa_broadaddr : NULL;
        else if (cmd == SIOCGIFDSTADDR_ && (ifa->ifa_flags & IFF_POINTOPOINT))
            sa = ifa->ifa_dstaddr;
        req->addr = in_from_host(sa);
        err = 0;
        break;
    }
    freeifaddrs(all);
    return err;
}

int netif_ioctl(int cmd, void *arg) {
    if (cmd == SIOCGIFCONF_)
        return netif_conf(arg);
    struct ifreq_ *req = arg;
    if (cmd == SIOCGIFNAME_) {
        char name[IF_NAMESIZE];
        if (req->value <= 0 || if_indextoname((unsigned) req->value, name) == NULL)
            return _ENODEV;
        memset(req->name, 0, sizeof(req->name));
        strncpy(req->name, name, sizeof(req->name) - 1);
        return 0;
    }

    char name[sizeof(req->name) + 1] = {0};
    memcpy(name, req->name, sizeof(req->name));
    unsigned index = if_nametoindex(name);
#ifdef __APPLE__
    // Linux programs ask for the loopback interface by its Linux name.
    if (index == 0 && strcmp(name, "lo") == 0) {
        strcpy(name, "lo0");
        index = if_nametoindex(name);
    }
#endif
    if (index == 0)
        return _ENODEV;
    switch (cmd) {
        case SIOCSIFFLAGS_:
            return _EPERM;
        case SIOCGIFINDEX_:
            req->value = (int32_t) index;
            return 0;
        case SIOCGIFMETRIC_:
            req->value = 0;
            return 0;
        case SIOCGIFTXQLEN_:
            req->value = 1000;
            return 0;
        case SIOCGIFMTU_: {
            int ctl = socket(AF_INET, SOCK_DGRAM, 0);
            if (ctl < 0)
                return errno_map();
            struct ifreq host = {0};
            memcpy(host.ifr_name, name, strlen(name) < sizeof(host.ifr_name) ? strlen(name) : sizeof(host.ifr_name) - 1);
            int err = ioctl(ctl, SIOCGIFMTU, &host) < 0 ? errno_map() : 0;
            close(ctl);
            req->value = host.ifr_mtu;
            return err;
        }
    }
    return netif_from_addrs(cmd, req, name);
}
