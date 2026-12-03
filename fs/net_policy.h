// Which destinations a guest socket may not reach: the phone's own device
// services. A loopback VPN that sideloading and debugging tools turn on
// (SideStore's StosVPN, LocalDevVPN, used by StikDebug) gives the phone a
// tunnel address in 10.7.0.0/24 (10.7.0.0 by default) and routes the target
// address there (10.7.0.1 by default) back to the phone's own services, such
// as lockdownd on TCP port 62078. Any app on the phone, and so any guest
// program, could then talk to them. By default the emulated socket layer
// refuses (fs/sock.c):
//   - every address in a loopback VPN subnet below, while one of the phone's
//     own interfaces has an address in that subnet (the VPN is on);
//   - a device-service port below on any address of the phone itself:
//     loopback, the unspecified address, an interface address, or any
//     link-local address (fe80::/10, 169.254.0.0/16): a link-local
//     destination with a scope such as fe80::1%lo0 names one of the phone's
//     own interfaces, and Darwin's getifaddrs reports such addresses with
//     the interface index embedded in bytes 2-3, so a byte compare misses
//     them.
// Everything else, loopback and LAN included, is allowed. The app may allow
// these destinations with sock_set_device_services_allowed() (fs/sock.h).
//
// Which addresses a guest server may listen on (net_policy_listen below):
// while the app's net.listen permission is off, a TCP or UDP bind to the
// unspecified (wildcard) address is narrowed to loopback, and a bind to any
// other address that is not loopback is refused. The app turns the
// permission on with sock_set_net_listen_allowed() (fs/sock.h).
//
// Header-only and free of kernel state so that the unit test can run the
// classifier alone (tests/arm64/net/net-policy-unit.c).
#ifndef FS_NET_POLICY_H
#define FS_NET_POLICY_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>

// Ports of device services on the phone: lockdownd (usbmuxd's and the
// developer tools' entry point to every other device service).
static const uint16_t net_policy_device_ports[] = {62078};

// Loopback VPN subnets, IPv4 network and prefix length.
static const struct {
    uint8_t network[4];
    unsigned prefix;
} net_policy_vpn_subnets[] = {
    {{10, 7, 0, 0}, 24},
};

// An address of either family: 4 or 16 bytes in network order.
struct net_policy_addr {
    int family; // AF_INET or AF_INET6
    uint8_t bytes[16];
};

static inline bool net_policy_device_port(uint16_t port) {
    for (size_t i = 0; i < sizeof(net_policy_device_ports) / sizeof(net_policy_device_ports[0]); i++)
        if (net_policy_device_ports[i] == port)
            return true;
    return false;
}

static inline bool net_policy_link_local(const struct net_policy_addr *a) {
    if (a->family == AF_INET)
        return a->bytes[0] == 169 && a->bytes[1] == 254;
    return a->family == AF_INET6 && a->bytes[0] == 0xfe && (a->bytes[1] & 0xc0) == 0x80;
}

// An IPv4-mapped IPv6 address (::ffff:a.b.c.d) becomes the IPv4 address,
// and a link-local IPv6 address loses a scope embedded in bytes 2-3.
static inline struct net_policy_addr net_policy_normalize(struct net_policy_addr a) {
    static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    if (a.family == AF_INET6 && memcmp(a.bytes, mapped, 12) == 0) {
        struct net_policy_addr v4 = {.family = AF_INET};
        memcpy(v4.bytes, a.bytes + 12, 4);
        return v4;
    }
    if (net_policy_link_local(&a))
        a.bytes[2] = a.bytes[3] = 0;
    return a;
}

// The index of the loopback VPN subnet an IPv4 address is in, or -1.
static inline int net_policy_vpn_subnet(const struct net_policy_addr *a) {
    if (a->family != AF_INET)
        return -1;
    for (size_t i = 0; i < sizeof(net_policy_vpn_subnets) / sizeof(net_policy_vpn_subnets[0]); i++) {
        unsigned prefix = net_policy_vpn_subnets[i].prefix;
        uint32_t net = (uint32_t) net_policy_vpn_subnets[i].network[0] << 24 |
            (uint32_t) net_policy_vpn_subnets[i].network[1] << 16 |
            (uint32_t) net_policy_vpn_subnets[i].network[2] << 8 | net_policy_vpn_subnets[i].network[3];
        uint32_t addr = (uint32_t) a->bytes[0] << 24 | (uint32_t) a->bytes[1] << 16 |
            (uint32_t) a->bytes[2] << 8 | a->bytes[3];
        uint32_t mask = prefix == 0 ? 0 : 0xffffffffu << (32 - prefix);
        if ((addr & mask) == (net & mask))
            return (int) i;
    }
    return -1;
}

// Loopback (127.0.0.0/8, ::1) or unspecified (0.0.0.0, ::): the phone itself.
static inline bool net_policy_self(const struct net_policy_addr *a) {
    if (a->family == AF_INET)
        return a->bytes[0] == 127 || (a->bytes[0] | a->bytes[1] | a->bytes[2] | a->bytes[3]) == 0;
    static const uint8_t zero[15] = {0};
    return a->family == AF_INET6 && memcmp(a->bytes, zero, 15) == 0 && a->bytes[15] <= 1;
}

static inline bool net_policy_same(const struct net_policy_addr *a, const struct net_policy_addr *b) {
    return a->family == b->family && memcmp(a->bytes, b->bytes, a->family == AF_INET ? 4 : 16) == 0;
}

// Whether a quick look says the destination might be refused, before the
// phone's interface addresses are read: a device port, or a VPN subnet.
static inline bool net_policy_candidate(struct net_policy_addr dest, uint16_t port) {
    dest = net_policy_normalize(dest);
    return net_policy_device_port(port) || net_policy_vpn_subnet(&dest) >= 0;
}

// Whether a guest may not send to dest:port, given the addresses of the
// phone's own interfaces (locals, count n).
static inline bool net_policy_refuses(struct net_policy_addr dest, uint16_t port,
                                      const struct net_policy_addr *locals, size_t n) {
    dest = net_policy_normalize(dest);
    int subnet = net_policy_vpn_subnet(&dest);
    if (subnet >= 0) {
        for (size_t i = 0; i < n; i++) {
            struct net_policy_addr local = net_policy_normalize(locals[i]);
            if (net_policy_vpn_subnet(&local) == subnet)
                return true;
        }
    }
    if (!net_policy_device_port(port))
        return false;
    if (net_policy_self(&dest) || net_policy_link_local(&dest))
        return true;
    for (size_t i = 0; i < n; i++) {
        struct net_policy_addr local = net_policy_normalize(locals[i]);
        if (net_policy_same(&dest, &local))
            return true;
    }
    return false;
}

// --- Listening ---

static inline bool net_policy_loopback(const struct net_policy_addr *a) {
    static const uint8_t one[16] = {[15] = 1};
    if (a->family == AF_INET)
        return a->bytes[0] == 127;
    return a->family == AF_INET6 && memcmp(a->bytes, one, 16) == 0;
}

static inline bool net_policy_unspecified(const struct net_policy_addr *a) {
    static const uint8_t zero[16] = {0};
    return (a->family == AF_INET || a->family == AF_INET6) &&
        memcmp(a->bytes, zero, a->family == AF_INET ? 4 : 16) == 0;
}

enum net_listen_rule {
    NET_LISTEN_KEEP,     // bind the address asked for
    NET_LISTEN_LOOPBACK, // bind loopback instead (net_policy_listen_loopback)
    NET_LISTEN_REFUSE,   // refuse the bind (EACCES)
};

// What a bind of a TCP or UDP (udp) socket to addr:port becomes while the
// net.listen permission is off. Loopback (127.0.0.0/8, ::1, and their
// IPv4-mapped forms) is kept. The unspecified address (0.0.0.0, ::,
// ::ffff:0.0.0.0) is narrowed to loopback, except a UDP bind to port 0: the
// host gives every unbound UDP socket that address and a free port at its
// first send, so the explicit form (a resolver's, for instance) is a client
// and gains nothing. Every other address, a phone's network address, a
// link-local or a multicast address, is refused, whatever the port.
static inline enum net_listen_rule net_policy_listen(struct net_policy_addr addr, uint16_t port, bool udp) {
    addr = net_policy_normalize(addr);
    if (net_policy_loopback(&addr))
        return NET_LISTEN_KEEP;
    if (net_policy_unspecified(&addr))
        return udp && port == 0 ? NET_LISTEN_KEEP : NET_LISTEN_LOOPBACK;
    return NET_LISTEN_REFUSE;
}

// The loopback address bound instead of an unspecified one, in the family it
// was asked in: 127.0.0.1 for 0.0.0.0 and ::ffff:0.0.0.0 (as ::ffff:127.0.0.1),
// ::1 for :: on an IPv6-only socket. A dual-stack :: (IPV6_V6ONLY off, the
// default) would take both families, but one host socket can be bound to one
// address only, so it gets ::ffff:127.0.0.1: IPv4 loopback, which
// http://127.0.0.1:PORT/ and most local clients use. Callers fall back to ::1
// where the host refuses an IPv4-mapped bind.
static inline struct net_policy_addr net_policy_listen_loopback(struct net_policy_addr asked, bool v6only) {
    struct net_policy_addr lo = {.family = asked.family};
    if (asked.family == AF_INET) {
        lo.bytes[0] = 127;
        lo.bytes[3] = 1;
    } else if (v6only && net_policy_unspecified(&asked)) {
        lo.bytes[15] = 1;
    } else {
        lo.bytes[10] = lo.bytes[11] = 0xff;
        lo.bytes[12] = 127;
        lo.bytes[15] = 1;
    }
    return lo;
}

#endif
