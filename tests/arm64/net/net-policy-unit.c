// The device-service classifier of fs/net_policy.h, alone: which
// destinations a guest socket may not reach, given the phone's interface
// addresses.
#include <arpa/inet.h>
#include <stdio.h>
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

int main(void) {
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
