// The classifiers of fs/net_policy.h, alone: which destinations a guest
// socket may not reach, given the phone's interface addresses, and what a
// bind becomes while the net.listen permission is off.
#include <arpa/inet.h>
#include <stdio.h>
#include <string.h>
#include "fs/net_policy.h"

static int failures;

static struct net_policy_addr addr(const char *text) {
    struct net_policy_addr a = {.family = strchr(text, ':') ? AF_INET6 : AF_INET};
    if (inet_pton(a.family, text, a.bytes) != 1) {
        printf("bad address %s\n", text);
        failures++;
    }
    return a;
}

static void check(const char *dest, unsigned port, const char *const *locals, int want) {
    struct net_policy_addr list[8];
    size_t n = 0;
    for (; locals[n] != NULL; n++)
        list[n] = addr(locals[n]);
    int got = net_policy_refuses(addr(dest), (uint16_t) port, list, n);
    printf("%-4s %-24s port %-5u %s\n", got == want ? "ok" : "FAIL", dest, port, got ? "refused" : "allowed");
    if (got != want)
        failures++;
}

static const char *const rule_names[] = {"keep", "loopback", "refuse"};

// net_policy_listen: what a bind becomes while net.listen is off; with
// loopback, the address bound instead (on a dual-stack socket, and on an
// IPv6-only one).
static void listen_check(const char *asked, unsigned port, int udp, enum net_listen_rule want,
                         const char *instead, const char *instead_v6only) {
    struct net_policy_addr a = addr(asked);
    enum net_listen_rule got = net_policy_listen(a, (uint16_t) port, udp);
    int ok = got == want;
    char text[INET6_ADDRSTRLEN] = "", text_v6only[INET6_ADDRSTRLEN] = "";
    if (got == NET_LISTEN_LOOPBACK) {
        struct net_policy_addr lo = net_policy_listen_loopback(a, false);
        struct net_policy_addr lo_v6only = net_policy_listen_loopback(a, true);
        inet_ntop(lo.family, lo.bytes, text, sizeof(text));
        inet_ntop(lo_v6only.family, lo_v6only.bytes, text_v6only, sizeof(text_v6only));
        ok = ok && lo.family == a.family && strcmp(text, instead) == 0 && strcmp(text_v6only, instead_v6only) == 0;
    }
    printf("%-4s bind %s %-20s port %-5u %s %s %s\n", ok ? "ok" : "FAIL", udp ? "UDP" : "TCP", asked, port,
           rule_names[got], text, text_v6only);
    if (!ok)
        failures++;
}

static void listen_checks(void) {
    for (int udp = 0; udp <= 1; udp++) {
        // Loopback, in every form, is kept.
        listen_check("127.0.0.1", 8000, udp, NET_LISTEN_KEEP, NULL, NULL);
        listen_check("127.0.0.1", 0, udp, NET_LISTEN_KEEP, NULL, NULL);
        listen_check("127.1.2.3", 8000, udp, NET_LISTEN_KEEP, NULL, NULL);
        listen_check("127.255.255.254", 0, udp, NET_LISTEN_KEEP, NULL, NULL);
        listen_check("::1", 8000, udp, NET_LISTEN_KEEP, NULL, NULL);
        listen_check("::ffff:127.0.0.1", 8000, udp, NET_LISTEN_KEEP, NULL, NULL);
        listen_check("::ffff:127.9.9.9", 0, udp, NET_LISTEN_KEEP, NULL, NULL);
        // The wildcard address listens on loopback instead.
        listen_check("0.0.0.0", 8000, udp, NET_LISTEN_LOOPBACK, "127.0.0.1", "127.0.0.1");
        listen_check("::", 8000, udp, NET_LISTEN_LOOPBACK, "::ffff:127.0.0.1", "::1");
        listen_check("::ffff:0.0.0.0", 8000, udp, NET_LISTEN_LOOPBACK, "::ffff:127.0.0.1", "::ffff:127.0.0.1");
        listen_check("0.0.0.0", 65535, udp, NET_LISTEN_LOOPBACK, "127.0.0.1", "127.0.0.1");
        // Everything else is refused, port 0 included.
        const char *refused[] = {"192.168.1.20", "10.0.0.5", "100.101.102.103", "8.8.8.8", "169.254.3.4",
                                 "fe80::1", "fe80:4::1", "fd00::5", "2001:db8::1", "::ffff:192.168.1.20",
                                 "::ffff:169.254.1.1", "224.0.0.251", "ff02::fb", "255.255.255.255",
                                 "0.0.0.1", "::2", "::127.0.0.1", "128.0.0.1", NULL};
        for (int i = 0; refused[i] != NULL; i++) {
            listen_check(refused[i], 8000, udp, NET_LISTEN_REFUSE, NULL, NULL);
            listen_check(refused[i], 0, udp, NET_LISTEN_REFUSE, NULL, NULL);
        }
    }
    // Port 0: a TCP listener on a free port is narrowed; an explicit UDP
    // wildcard bind to port 0 is the address every UDP client gets anyway.
    listen_check("0.0.0.0", 0, 0, NET_LISTEN_LOOPBACK, "127.0.0.1", "127.0.0.1");
    listen_check("::", 0, 0, NET_LISTEN_LOOPBACK, "::ffff:127.0.0.1", "::1");
    listen_check("::ffff:0.0.0.0", 0, 0, NET_LISTEN_LOOPBACK, "::ffff:127.0.0.1", "::ffff:127.0.0.1");
    listen_check("0.0.0.0", 0, 1, NET_LISTEN_KEEP, NULL, NULL);
    listen_check("::", 0, 1, NET_LISTEN_KEEP, NULL, NULL);
    listen_check("::ffff:0.0.0.0", 0, 1, NET_LISTEN_KEEP, NULL, NULL);
    // Multicast receivers bind a fixed port: narrowed, so nothing from the
    // network arrives.
    listen_check("0.0.0.0", 5353, 1, NET_LISTEN_LOOPBACK, "127.0.0.1", "127.0.0.1");
    listen_check("::", 5353, 1, NET_LISTEN_LOOPBACK, "::ffff:127.0.0.1", "::1");
}

int main(void) {
    listen_checks();
    const char *wifi[] = {"127.0.0.1", "::1", "192.168.1.20", "fe80::1", NULL};
    const char *vpn[] = {"127.0.0.1", "::1", "192.168.1.20", "10.7.0.0", NULL};
    const char *vpn6[] = {"::1", "::ffff:10.7.0.0", NULL}; // the VPN's address in mapped form
    // Without the loopback VPN.
    check("127.0.0.1", 62078, wifi, 1);
    check("127.0.0.2", 62078, wifi, 1);
    check("0.0.0.0", 62078, wifi, 1);
    check("::1", 62078, wifi, 1);
    check("::", 62078, wifi, 1);
    check("::ffff:127.0.0.1", 62078, wifi, 1);
    check("192.168.1.20", 62078, wifi, 1);
    check("::ffff:192.168.1.20", 62078, wifi, 1);
    check("fe80::1", 62078, wifi, 1);
    check("fe80::99", 62078, wifi, 1);          // any link-local: the phone's own link
    check("fe80:1::1", 62078, wifi, 1);         // Darwin's embedded scope
    check("169.254.3.4", 62078, wifi, 1);
    check("::ffff:169.254.3.4", 62078, wifi, 1);
    check("fe80::99", 443, wifi, 0);
    check("127.0.0.1", 8080, wifi, 0);
    check("::1", 8080, wifi, 0);
    check("192.168.1.20", 22, wifi, 0);
    check("192.168.1.30", 62078, wifi, 0); // another machine on the LAN
    check("10.7.0.1", 62078, wifi, 0);     // a 10.7.0.0/24 LAN, no VPN
    check("10.7.0.1", 80, wifi, 0);
    check("8.8.8.8", 53, wifi, 0);
    // With it: the whole subnet, any port.
    check("10.7.0.1", 62078, vpn, 1);
    check("10.7.0.1", 80, vpn, 1);
    check("10.7.0.0", 80, vpn, 1);
    check("::ffff:10.7.0.1", 443, vpn, 1);
    check("10.7.1.1", 80, vpn, 0);
    check("10.7.0.1", 80, vpn6, 1);
    check("127.0.0.1", 8080, vpn, 0);
    check("192.168.1.1", 443, vpn, 0);
    // The quick look lets ordinary destinations through without the list.
    struct net_policy_addr lan = addr("192.168.1.1"), dev = addr("10.7.0.1");
    int quick = !net_policy_candidate(lan, 443) && net_policy_candidate(lan, 62078) && net_policy_candidate(dev, 80);
    printf("%-4s quick look\n", quick ? "ok" : "FAIL");
    if (!quick)
        failures++;
    if (failures) {
        printf("net-policy-unit-failed %d\n", failures);
        return 1;
    }
    printf("net-policy-unit-ok\n");
    return 0;
}
