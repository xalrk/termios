#ifndef SYS_SOCK_H
#define SYS_SOCK_H

#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include "kernel/errno.h"
#include "fs/fd.h"
#include "misc.h"
#include "debug.h"

int_t sys_socketcall(dword_t call_num, addr_t args_addr);

// Whether guest sockets may reach the phone's own device services (see
// fs/net_policy.h): false by default. For the app, once the user allows it;
// safe to call from any thread at any time, and it applies to the next
// connect, sendto or sendmsg.
void sock_set_device_services_allowed(bool allowed);
bool sock_device_services_allowed(void);
// Whether guest TCP and UDP sockets may listen on the phone's network
// addresses (fs/net_policy.h, net.listen). In the app false until the app
// sets it from its policy; in the command-line runtime true, unless the
// environment has ISH_NET_LISTEN=0. Any thread, any time; it applies to the
// next bind, listen or multicast join. While false, a wildcard bind listens
// on loopback, and a bind to another address fails with EACCES. Switching it
// to false also cuts off the sockets it let reach the network: listeners
// there stop listening, UDP sockets bound there and connections accepted
// there fail every later call with ENETDOWN (fs/sock.c sock_revoke).
void sock_set_net_listen_allowed(bool allowed);
bool sock_net_listen_allowed(void);
// Called for each refusal while net.listen is off, on the guest thread that
// asked, with a short description such as "bind 192.168.1.20:8000". The app
// sets it once at startup, to list refusals in its activity log.
extern void (*sock_listen_refused_hook)(const char *what);
// A socket whose sends are messages (datagram, sequenced packet, raw):
// one write is one message.
bool sock_is_message_socket(struct fd *fd);

// Whether a TCP socket has an urgent byte that has not been read, on a host
// whose poll() does not say it (Darwin). False elsewhere.
bool sock_urgent(struct fd *sock);
// Releases messages in flight that only sockets in flight could receive
// (fs/sock.c); fd_close calls it.
void sock_scm_collect(void);
extern const struct fd_ops socket_fdops;
// Whether descriptor fd_no is a socket with a receive (or, for sending, a
// send) timeout set. Linux ends such a socket's wait with EINTR when a
// signal arrives, even with SA_RESTART: a restart would start the timeout
// over, and a periodic signal would keep it from ever expiring.
bool sock_wait_is_timed(fd_t fd_no, bool sending);

int_t sys_socket(dword_t domain, dword_t type, dword_t protocol);
int_t sys_bind(fd_t sock_fd, addr_t sockaddr_addr, uint_t sockaddr_len);
int_t sys_connect(fd_t sock_fd, addr_t sockaddr_addr, uint_t sockaddr_len);
int_t sys_listen(fd_t sock_fd, int_t backlog);
int_t sys_accept(fd_t sock_fd, addr_t sockaddr_addr, addr_t sockaddr_len_addr);
int_t sys_accept4(fd_t sock_fd, addr_t sockaddr_addr, addr_t sockaddr_len_addr, int_t flags);
int_t sys_getsockname(fd_t sock_fd, addr_t sockaddr_addr, addr_t sockaddr_len_addr);
int_t sys_getpeername(fd_t sock_fd, addr_t sockaddr_addr, addr_t sockaddr_len_addr);
int_t sys_socketpair(dword_t domain, dword_t type, dword_t protocol, addr_t sockets_addr);
int_t sys_sendto(fd_t sock_fd, addr_t buffer_addr, dword_t len, dword_t flags, addr_t sockaddr_addr, dword_t sockaddr_len);
int_t sys_recvfrom(fd_t sock_fd, addr_t buffer_addr, dword_t len, dword_t flags, addr_t sockaddr_addr, addr_t sockaddr_len_addr);
int_t sys_shutdown(fd_t sock_fd, dword_t how);
int_t sys_setsockopt(fd_t sock_fd, dword_t level, dword_t option, addr_t value_addr, dword_t value_len);
int_t sys_getsockopt(fd_t sock_fd, dword_t level, dword_t option, addr_t value_addr, addr_t len_addr);
int_t sys_sendmsg(fd_t sock_fd, addr_t msghdr_addr, int_t flags);
int_t sys_recvmsg(fd_t sock_fd, addr_t msghdr_addr, int_t flags);
int_t sys_sendmmsg(fd_t sock_fd, addr_t msgvec_addr, uint_t msgvec_len, int_t flags);
int_t sys_recvmmsg(fd_t sock_fd, addr_t msg_vec, uint_t vec_len, int_t flags, addr_t timeout_addr);

#define SOCKADDR_DATA_MAX 108

struct sockaddr_ {
    uint16_t family;
    char data[14];
};
struct sockaddr_max_ {
    uint16_t family;
    char data[SOCKADDR_DATA_MAX];
};

size_t sockaddr_size(void *p);
// result comes from malloc
struct sockaddr *sockaddr_to_real(void *p);

struct msghdr_ {
    addr_t msg_name;
    uint_t msg_namelen;
    addr_t msg_iov;
    uint_t msg_iovlen;
    addr_t msg_control;
    uint_t msg_controllen;
    int_t msg_flags;
};

#ifdef GUEST_ARM64
// ARM64 Linux uses 64-bit pointers and size_t in msghdr
struct msghdr64_ {
    uint64_t msg_name;       // void *
    uint32_t msg_namelen;    // socklen_t
    uint32_t _pad0;
    uint64_t msg_iov;        // struct iovec *
    uint64_t msg_iovlen;     // size_t
    uint64_t msg_control;    // void *
    uint64_t msg_controllen; // size_t
    int32_t  msg_flags;
    int32_t  _pad1;
};
#endif

struct cmsghdr_ {
    dword_t len;
    int_t level;
    int_t type;
    uint8_t data[];
};
#ifdef GUEST_ARM64
struct cmsghdr64_ {
    uint64_t len;
    int32_t level;
    int32_t type;
    uint8_t data[];
};
#endif
#define SCM_RIGHTS_ 1
#define SCM_CREDENTIALS_ 2
// copied and ported from musl
#define CMSG_LEN_(cmsg) (((cmsg)->len + sizeof(dword_t) - 1) & ~(dword_t)(sizeof(dword_t) - 1))
#define CMSG_NEXT_(cmsg) ((uint8_t *)(cmsg) + CMSG_LEN_(cmsg))
#define CMSG_NXTHDR_(cmsg, mhdr_end) ((cmsg)->len < sizeof (struct cmsghdr_) || \
        CMSG_LEN_(cmsg) + sizeof(struct cmsghdr_) >= (size_t) (mhdr_end - (uint8_t *)(cmsg)) \
        ? NULL : (struct cmsghdr_ *)CMSG_NEXT_(cmsg))
#ifdef GUEST_ARM64
#define CMSG_LEN64_(cmsg) (((cmsg)->len + sizeof(uint64_t) - 1) & ~(uint64_t)(sizeof(uint64_t) - 1))
#define CMSG_NEXT64_(cmsg) ((uint8_t *)(cmsg) + CMSG_LEN64_(cmsg))
#define CMSG_NXTHDR64_(cmsg, mhdr_end) ((cmsg)->len < sizeof (struct cmsghdr64_) || \
        CMSG_LEN64_(cmsg) + sizeof(struct cmsghdr64_) >= (size_t) (mhdr_end - (uint8_t *)(cmsg)) \
        ? NULL : (struct cmsghdr64_ *)CMSG_NEXT64_(cmsg))
#endif

// Guest descriptors passed with one message (fs/sock.c, scm_sweep).
struct scm {
    struct list link;   // on the list of descriptors in flight
    // The sending process, and the receiving socket when it is known (a
    // socket pair or a connected stream): no reference; taken and published
    // under peer_lock and scm_lock together, and cleared, with both held,
    // when that socket closes (fs/sock.c).
    pid_t_ sender;
    struct fd *receiver;
    uint64_t id;        // unique, to find it again after the host send
    bool sending;       // the host send has not returned yet (scm_lock)
    dev_t dev;          // identity of the host descriptor that names them
    ino_t ino;
    int keep;           // the other end of that pipe, or -1
    struct ucred_ cred; // who sent it
    unsigned num_fds;
    struct fd *fds[];
};

#define PF_LOCAL_ 1
#define PF_INET_ 2
#define PF_INET6_ 10
#define AF_LOCAL_ PF_LOCAL_
#define AF_INET_ PF_INET_
#define AF_INET6_ PF_INET6_
static inline int sock_family_to_real(int fake) {
    switch (fake) {
        case PF_LOCAL_: return PF_LOCAL;
        case PF_INET_: return PF_INET;
        case PF_INET6_: return PF_INET6;
    }
    return -1;
}
static inline int sock_family_from_real(int fake) {
    switch (fake) {
        case PF_LOCAL: return PF_LOCAL_;
        case PF_INET: return PF_INET_;
        case PF_INET6: return PF_INET6_;
    }
    return -1;
}

#define SOCK_STREAM_ 1
#define SOCK_DGRAM_ 2
#define SOCK_RAW_ 3
#define SOCK_SEQPACKET_ 5
#define SOCK_NONBLOCK_ 0x800
#define SOCK_CLOEXEC_ 0x80000

static inline int sock_type_to_real(int type, int protocol) {
    switch (type & 0xff) {
        case SOCK_STREAM_:
            if (protocol != 0 && protocol != IPPROTO_TCP)
                return -1;
            return SOCK_STREAM;
        case SOCK_DGRAM_:
            switch (protocol) {
                default:
                    return -1;
                case 0:
                case IPPROTO_UDP:
                case IPPROTO_ICMP:
                case IPPROTO_ICMPV6:
                    break;
            }
            return SOCK_DGRAM;
        case SOCK_RAW_:
            switch (protocol) {
                default:
                    return -1;
                case IPPROTO_RAW:
                case IPPROTO_UDP:
                case IPPROTO_ICMP:
                case IPPROTO_ICMPV6:
                    break;
            }
            return SOCK_DGRAM;
        case SOCK_SEQPACKET_:
            // macOS doesn't support SOCK_SEQPACKET; for AF_UNIX,
            // SOCK_STREAM is functionally equivalent (reliable, ordered,
            // bidirectional). Rust std uses SOCK_SEQPACKET for spawn pipes.
            if (protocol != 0)
                return -1;
            return SOCK_STREAM;
    }
    return -1;
}

#define MSG_OOB_ 0x1
#define MSG_PEEK_ 0x2
#define MSG_CTRUNC_  0x8
#define MSG_TRUNC_  0x20
#define MSG_DONTWAIT_ 0x40
#define MSG_EOR_    0x80
#define MSG_WAITALL_ 0x100
#define MSG_ERRQUEUE_ 0x2000
#define MSG_NOSIGNAL_ 0x4000
#define MSG_MORE_ 0x8000
#define MSG_WAITFORONE_ 0x10000
#define MSG_CMSG_CLOEXEC_ 0x40000000

static inline int sock_flags_to_real(int fake) {
    int real = 0;
    if (fake & MSG_OOB_) real |= MSG_OOB;
    if (fake & MSG_PEEK_) real |= MSG_PEEK;
    if (fake & MSG_CTRUNC_) real |= MSG_CTRUNC;
    if (fake & MSG_TRUNC_) real |= MSG_TRUNC;
    if (fake & MSG_DONTWAIT_) real |= MSG_DONTWAIT;
    if (fake & MSG_EOR_) real |= MSG_EOR;
    if (fake & MSG_WAITALL_) real |= MSG_WAITALL;
#ifdef MSG_ERRQUEUE
    if (fake & MSG_ERRQUEUE_) real |= MSG_ERRQUEUE;
#endif
#ifdef MSG_MORE
    if (fake & MSG_MORE_) real |= MSG_MORE;
#endif
    if (fake & ~(MSG_OOB_|MSG_PEEK_|MSG_CTRUNC_|MSG_TRUNC_|MSG_DONTWAIT_|MSG_EOR_|MSG_WAITALL_|MSG_ERRQUEUE_|MSG_NOSIGNAL_|MSG_MORE_))
        TRACE("unimplemented socket flags %d\n", fake);
    return real;
}
static inline int sock_flags_from_real(int real) {
    int fake = 0;
    if (real & MSG_OOB) fake |= MSG_OOB_;
    if (real & MSG_PEEK) fake |= MSG_PEEK_;
    if (real & MSG_CTRUNC) fake |= MSG_CTRUNC_;
    if (real & MSG_TRUNC) fake |= MSG_TRUNC_;
    if (real & MSG_DONTWAIT) fake |= MSG_DONTWAIT_;
    if (real & MSG_EOR) fake |= MSG_EOR_;
    if (real & MSG_WAITALL) fake |= MSG_WAITALL_;
#ifdef MSG_ERRQUEUE
    if (real & MSG_ERRQUEUE) fake |= MSG_ERRQUEUE_;
#endif
    if (real & ~(MSG_OOB|MSG_PEEK|MSG_CTRUNC|MSG_TRUNC|MSG_DONTWAIT|MSG_EOR|MSG_WAITALL
#ifdef MSG_ERRQUEUE
        |MSG_ERRQUEUE
#endif
        ))
        TRACE("unimplemented socket flags %d\n", real);
    return fake;
}

#define SOL_SOCKET_ 1

#define SO_REUSEADDR_ 2
#define SO_TYPE_ 3
#define SO_ERROR_ 4
#define SO_DONTROUTE_ 5
#define SO_BROADCAST_ 6
#define SO_SNDBUF_ 7
#define SO_RCVBUF_ 8
#define SO_KEEPALIVE_ 9
#define SO_OOBINLINE_ 10
#define SO_PRIORITY_ 12
#define SO_LINGER_ 13
#define SO_REUSEPORT_ 15
#define SO_PASSCRED_ 16
#define SO_PEERCRED_ 17
#define SO_RCVLOWAT_ 18
#define SO_SNDLOWAT_ 19
#define SO_TIMESTAMP_ 29
#define SO_ACCEPTCONN_ 30
#define SO_SNDBUFFORCE_ 32
#define SO_RCVBUFFORCE_ 33
#define SO_PROTOCOL_ 38
#define SO_DOMAIN_ 39
// 64-bit guests (musl and glibc on arm64) use 20 and 21, with a 64-bit
// struct timeval; 66 and 67 are the _NEW numbers, the same layout there.
#define SO_RCVTIMEO_OLD_ 20
#define SO_SNDTIMEO_OLD_ 21
#define SO_RCVTIMEO_ 66
#define SO_SNDTIMEO_ 67
#define IP_TOS_ 1
#define IP_TTL_ 2
#define IP_HDRINCL_ 3
#define IP_RETOPTS_ 7
#define IP_MTU_DISCOVER_ 10
#define IP_RECVERR_ 11
#define IP_RECVTTL_ 12
#define IP_RECVTOS_ 13
#define IP_FREEBIND_ 15
#define IP_BIND_ADDRESS_NO_PORT_ 24
#define IP_MULTICAST_IF_ 32
#define IP_MULTICAST_TTL_ 33
#define IP_MULTICAST_LOOP_ 34
#define TCP_NODELAY_ 1
#define TCP_MAXSEG_ 2
#define TCP_CORK_ 3
#define TCP_KEEPIDLE_ 4
#define TCP_KEEPINTVL_ 5
#define TCP_KEEPCNT_ 6
#define TCP_SYNCNT_ 7
#define TCP_LINGER2_ 8
#define TCP_DEFER_ACCEPT_ 9
#define TCP_WINDOW_CLAMP_ 10
#define TCP_INFO_ 11
#define TCP_QUICKACK_ 12
#define TCP_CONGESTION_ 13
#define TCP_USER_TIMEOUT_ 18
#define TCP_FASTOPEN_ 23
#define TCP_NOTSENT_LOWAT_ 25
#define TCP_FASTOPEN_CONNECT_ 30
#define IPV6_UNICAST_HOPS_ 16
#define IPV6_MULTICAST_IF_ 17
#define IPV6_MULTICAST_HOPS_ 18
#define IPV6_MULTICAST_LOOP_ 19
#define IPV6_MTU_DISCOVER_ 23
#define IPV6_RECVERR_ 25
#define IPV6_DONTFRAG_ 62
#define IPV6_V6ONLY_ 26
#define IPV6_TCLASS_ 67
#define ICMP6_FILTER_ 1

static inline int sock_opt_to_real(int fake, int level) {
    switch (level) {
        case SOL_SOCKET_: switch (fake) {
            case SO_REUSEADDR_: return SO_REUSEADDR;
            case SO_TYPE_: return SO_TYPE;
            case SO_ERROR_: return SO_ERROR;
            case SO_BROADCAST_: return SO_BROADCAST;
            case SO_KEEPALIVE_: return SO_KEEPALIVE;
#ifdef __APPLE__
            // Darwin's SO_LINGER counts hundredths of a second.
            case SO_LINGER_: return SO_LINGER_SEC;
#else
            case SO_LINGER_: return SO_LINGER;
#endif
            case SO_SNDBUF_: return SO_SNDBUF;
            case SO_RCVBUF_: return SO_RCVBUF;
            case SO_TIMESTAMP_: return SO_TIMESTAMP;
            case SO_RCVTIMEO_: return SO_RCVTIMEO;
            case SO_SNDTIMEO_: return SO_SNDTIMEO;
#ifdef GUEST_ARM64
            case SO_RCVTIMEO_OLD_: return SO_RCVTIMEO;
            case SO_SNDTIMEO_OLD_: return SO_SNDTIMEO;
#endif
            case SO_REUSEPORT_: return SO_REUSEPORT;
            case SO_DONTROUTE_: return SO_DONTROUTE;
            case SO_OOBINLINE_: return SO_OOBINLINE;
            case SO_RCVLOWAT_: return SO_RCVLOWAT;
            case SO_SNDLOWAT_: return SO_SNDLOWAT;
        } break;
        case IPPROTO_TCP: switch (fake) {
            case TCP_NODELAY_: return TCP_NODELAY;
#if !defined(__APPLE__)
            // A Darwin host is not given TCP_CORK (sys_setsockopt).
            case TCP_CORK_: return TCP_CORK;
#endif
#if defined(__APPLE__)
            case TCP_KEEPIDLE_: return TCP_KEEPALIVE; // macOS equivalent
#else
            case TCP_KEEPIDLE_: return TCP_KEEPIDLE;
#endif
            case TCP_KEEPINTVL_: return TCP_KEEPINTVL;
            case TCP_KEEPCNT_: return TCP_KEEPCNT;
            case TCP_MAXSEG_: return TCP_MAXSEG;
            case TCP_NOTSENT_LOWAT_: return TCP_NOTSENT_LOWAT;
#if defined(__linux__)
            case TCP_INFO_: return TCP_INFO;
            case TCP_CONGESTION_: return TCP_CONGESTION;
#endif
        } break;
        case IPPROTO_IP: switch (fake) {
            case IP_TOS_: return IP_TOS;
            case IP_TTL_: return IP_TTL;
            case IP_HDRINCL_: return IP_HDRINCL;
            case IP_RETOPTS_: return IP_RETOPTS;
            case IP_RECVERR_:
#ifdef IP_RECVERR
                return IP_RECVERR;
#else
                return 0;
#endif
            case IP_RECVTTL_: return IP_RECVTTL;
            case IP_MULTICAST_IF_: return IP_MULTICAST_IF;
            case IP_MULTICAST_TTL_: return IP_MULTICAST_TTL;
            case IP_MULTICAST_LOOP_: return IP_MULTICAST_LOOP;
            case IP_RECVTOS_: return IP_RECVTOS;
        } break;
        case IPPROTO_IPV6: switch (fake) {
            case IPV6_UNICAST_HOPS_: return IPV6_UNICAST_HOPS;
            case IPV6_RECVERR_:
#ifdef IPV6_RECVERR
                return IPV6_RECVERR;
#else
                return 0;
#endif
            case IPV6_TCLASS_: return IPV6_TCLASS;
            case IPV6_MULTICAST_IF_: return IPV6_MULTICAST_IF;
            case IPV6_MULTICAST_HOPS_: return IPV6_MULTICAST_HOPS;
            case IPV6_MULTICAST_LOOP_: return IPV6_MULTICAST_LOOP;
            case IPV6_V6ONLY_: return IPV6_V6ONLY;
        } break;
    }
    return -1;
}

static inline int sock_level_to_real(int fake) {
    if (fake == SOL_SOCKET_)
        return SOL_SOCKET;
    return fake;
}

extern const char *sock_tmp_prefix;

struct tcp_info_ {
    uint8_t state;
    uint8_t ca_state;
    uint8_t retransmits;
    uint8_t probes;
    uint8_t backoff;
    uint8_t options;
    uint8_t snd_wscale:4, rcv_wscale:4;

    uint32_t rto;
    uint32_t ato;
    uint32_t snd_mss;
    uint32_t rcv_mss;

    uint32_t unacked;
    uint32_t sacked;
    uint32_t lost;
    uint32_t retrans;
    uint32_t fackets;

    uint32_t last_data_sent;
    uint32_t last_ack_sent;
    uint32_t last_data_recv;
    uint32_t last_ack_recv;

    uint32_t pmtu;
    uint32_t rcv_ssthresh;
    uint32_t rtt;
    uint32_t rttvar;
    uint32_t snd_ssthresh;
    uint32_t snd_cwnd;
    uint32_t advmss;
    uint32_t reordering;

    uint32_t rcv_rtt;
    uint32_t rcv_space;

    uint32_t total_retrans;
};

#endif
