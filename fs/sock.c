#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <net/if.h>
#include <poll.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#include "kernel/random.h"
#include "kernel/calls.h"
#include "fs/fd.h"
#include "fs/inode.h"
#include "fs/path.h"
#include "fs/poll.h"
#include "fs/real.h"
#include "fs/sock.h"
#include "debug.h"

#define SOCKET_TYPE_MASK 0xf

const struct fd_ops socket_fdops;

// A netlink socket always exists for mq_notify: C libraries make one for a
// notification that starts a thread, and the kernel sends it the 32 bytes the
// library is waiting for (netlink_notify_socket).
//
// Opt-in, read-only route-netlink compatibility. Replies use a bounded datagram
// socketpair so existing poll/epoll readiness follows the receive queue. Never
// block the sending guest waiting for itself to drain that queue.
#include "fs/netlink.h"
#include "fs/netif.h"
#include "fs/net_policy.h"
#include <ifaddrs.h>
#include <limits.h>
#include <stdatomic.h>
#ifdef __APPLE__
#include <TargetConditionals.h>
#endif

bool ish_netlink_stub_enabled(void) {
    const char *v = getenv("ISH_NETLINK_STUB");
    return v != NULL && strcmp(v, "1") == 0;
}

static lock_t netlink_lock = LOCK_INITIALIZER;
static struct list netlink_sockets = LIST_INITIALIZER(netlink_sockets);
static uint32_t netlink_next_port = 0x80000000;
static int sock_wait_readable(struct fd *sock);
static void sock_note_exposed(struct fd *sock, const void *sockaddr, size_t len, uint8_t how);
static void sock_revoke(struct fd *sock);
static void sock_forget_exposed(struct fd *sock);

// Cut off when net.listen was switched off (sock_revoke_exposed).
static bool sock_revoked(struct fd *sock) {
    return __atomic_load_n(&sock->socket.net_revoked, __ATOMIC_ACQUIRE);
}

static bool fd_is_netlink_stub(struct fd *fd) {
    return fd != NULL && fd->ops == &socket_fdops && fd->socket.domain == AF_NETLINK_;
}
static bool netlink_port_used(uint32_t port, struct fd *except) {
    struct fd *fd;
    list_for_each_entry(&netlink_sockets, fd, socket.netlink_link)
        if (fd != except && fd->socket.netlink_port == port) return true;
    return false;
}
static int netlink_name(struct fd *fd, addr_t addr, uint32_t capacity) {
    lock(&netlink_lock);
    struct sockaddr_nl_ nl = { .family = AF_NETLINK_,
        .pid = fd->socket.netlink_port, .groups = fd->socket.netlink_groups };
    unlock(&netlink_lock);
    if (capacity > sizeof(nl)) capacity = sizeof(nl);
    return capacity && user_write(addr, &nl, capacity) ? _EFAULT : 0;
}
static int netlink_bind(struct fd *fd, addr_t addr, uint32_t size) {
    struct sockaddr_nl_ nl;
    if (size < sizeof(nl)) return _EINVAL;
    if (user_get(addr, nl)) return _EFAULT;
    if (nl.family != AF_NETLINK_) return _EINVAL;
    if (nl.groups && !ish_netlink_stub_enabled()) return _EAFNOSUPPORT;
    lock(&netlink_lock);
    int error = 0;
    if (fd->socket.netlink_bound && nl.pid && nl.pid != fd->socket.netlink_port)
        error = _EINVAL;
    else if (nl.pid && netlink_port_used(nl.pid, fd)) error = _EADDRINUSE;
    else {
        if (nl.pid) fd->socket.netlink_port = nl.pid;
        fd->socket.netlink_bound = true;
        fd->socket.netlink_groups = nl.groups;
    }
    unlock(&netlink_lock);
    // Group subscriptions are recorded but no multicast events are generated.
    return error;
}
static int netlink_destination(addr_t addr, uint32_t size) {
    if (!addr) return 0; // Implicit kernel destination.
    struct sockaddr_nl_ nl;
    if (size < sizeof(nl)) return _EINVAL;
    if (user_get(addr, nl)) return _EFAULT;
    if (nl.family != AF_NETLINK_) return _EINVAL;
    return nl.pid || nl.groups ? _EPERM : 0;
}
static int netlink_stub_reply(struct fd *fd, const void *req, size_t size) {
    // Nothing answers: the error a program got when there was no socket.
    if (!ish_netlink_stub_enabled()) return _EAFNOSUPPORT;
    if (size > NETLINK_BUFFER_SIZE) return _EMSGSIZE;
    char reply[NETLINK_BUFFER_SIZE];
    lock(&netlink_lock);
    fd->socket.netlink_bound = true;
    uint32_t port = fd->socket.netlink_port;
    unlock(&netlink_lock);
    int len = netlink_snapshot(req, size, port, reply, sizeof(reply));
    if (len < 0) return len;
    if (send(fd->socket.netlink_peer_fd, reply, len, MSG_DONTWAIT) < 0)
        return errno_map();
    return size;
}
static int netlink_receive(struct fd *fd, void *buf, size_t size, int flags) {
    // MSG_WAITALL says nothing for a message, nor MSG_NOSIGNAL for a receive.
    if (flags & ~(MSG_PEEK_ | MSG_DONTWAIT_ | MSG_TRUNC_ | MSG_WAITALL_ | MSG_NOSIGNAL_)) return _EOPNOTSUPP;
    int host_flags = (flags & MSG_PEEK_) ? MSG_PEEK : 0;
    for (;;) {
        int n = recv(fd->real_fd, buf, size, host_flags | MSG_DONTWAIT);
        if (n >= 0) return n;
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
            return errno_map();
        if ((flags & MSG_DONTWAIT_) || (fd_getflags(fd) & O_NONBLOCK_)) return _EAGAIN;
        int err = sock_wait_readable(fd);
        if (err < 0) return err;
    }
}
struct netlink_iov { addr_t base; size_t len; };
static int netlink_iovs(addr_t addr, uint64_t count, struct netlink_iov *iov, size_t *size) {
    if (count > 1024) return _EMSGSIZE;
    *size = 0;
    for (size_t i = 0; i < count; i++) {
#ifdef GUEST_ARM64
        struct iovec64_ iv;
#else
        struct iovec_ iv;
#endif
        if (user_get(addr + i * sizeof(iv), iv)) return _EFAULT;
        if (iv.len > SIZE_MAX - *size) return _EMSGSIZE;
        iov[i] = (struct netlink_iov) {(addr_t) iv.base, iv.len};
        *size += iv.len;
    }
    return 0;
}
static int netlink_stub_sendmsg(struct fd *sock, addr_t addr, int flags) {
    if (flags & ~(MSG_DONTWAIT_ | 0x4000 /* MSG_NOSIGNAL */)) return _EOPNOTSUPP;
#ifdef GUEST_ARM64
    struct msghdr64_ m;
#else
    struct msghdr_ m;
#endif
    if (user_get(addr, m)) return _EFAULT;
    if (m.msg_controllen) return _EOPNOTSUPP;
    int err = netlink_destination(m.msg_name, m.msg_namelen);
    if (err < 0) return err;
    struct netlink_iov iov[1024];
    size_t total;
    err = netlink_iovs(m.msg_iov, m.msg_iovlen, iov, &total);
    if (err < 0) return err;
    if (total > NETLINK_BUFFER_SIZE) return _EMSGSIZE;
    char buf[NETLINK_BUFFER_SIZE];
    size_t off = 0;
    for (size_t i = 0; i < m.msg_iovlen; i++) {
        if (iov[i].len && user_read(iov[i].base, buf + off, iov[i].len)) return _EFAULT;
        off += iov[i].len;
    }
    return netlink_stub_reply(sock, buf, total);
}
static int netlink_stub_recvmsg(struct fd *sock, addr_t addr, int flags) {
#ifdef GUEST_ARM64
    struct msghdr64_ m;
#else
    struct msghdr_ m;
#endif
    if (user_get(addr, m)) return _EFAULT;
    struct netlink_iov iov[1024];
    size_t capacity;
    int err = netlink_iovs(m.msg_iov, m.msg_iovlen, iov, &capacity);
    if (err < 0) return err;
    char buf[NETLINK_BUFFER_SIZE];
    int n = netlink_receive(sock, buf, sizeof(buf), flags);
    if (n < 0) return n;
    size_t copied = 0;
    for (size_t i = 0; i < m.msg_iovlen && copied < (size_t) n; i++) {
        size_t len = iov[i].len;
        if (len > (size_t) n - copied) len = n - copied;
        if (len && user_write(iov[i].base, buf + copied, len)) return _EFAULT;
        copied += len;
    }
    if (m.msg_name) {
        struct sockaddr_nl_ sender = {.family = AF_NETLINK_};
        size_t len = m.msg_namelen < sizeof(sender) ? m.msg_namelen : sizeof(sender);
        if (len && user_write(m.msg_name, &sender, len)) return _EFAULT;
        m.msg_namelen = sizeof(sender);
    } else m.msg_namelen = 0;
    m.msg_controllen = 0;
    m.msg_flags = capacity < (size_t) n ? MSG_TRUNC_ : 0;
    if (user_put(addr, m)) return _EFAULT;
    return flags & MSG_TRUNC_ ? n : (int) copied;
}
static int netlink_recvfrom(struct fd *sock, addr_t buf_addr, size_t size, int flags,
                            addr_t name, addr_t len_addr) {
    uint32_t capacity = 0;
    if (name && (!len_addr || user_get(len_addr, capacity))) return _EFAULT;
    char buf[NETLINK_BUFFER_SIZE];
    int n = netlink_receive(sock, buf, sizeof(buf), flags);
    if (n < 0) return n;
    size_t copied = size < (size_t) n ? size : (size_t) n;
    if (copied && user_write(buf_addr, buf, copied)) return _EFAULT;
    if (name) {
        struct sockaddr_nl_ sender = {.family = AF_NETLINK_};
        size_t len = capacity < sizeof(sender) ? capacity : sizeof(sender);
        if (len && user_write(name, &sender, len)) return _EFAULT;
        capacity = sizeof(sender);
        if (user_put(len_addr, capacity)) return _EFAULT;
    }
    return flags & MSG_TRUNC_ ? n : (int) copied;
}
int netlink_notify_socket(fd_t f) {
    struct fd *fd FD_REF = f_get_retained(f);
    if (fd == NULL) return _EBADF;
    if (fd->ops != &socket_fdops) return _ENOTSOCK;
    if (!fd_is_netlink_stub(fd)) return _EINVAL;
    int host = fcntl(fd->socket.netlink_peer_fd, F_DUPFD_CLOEXEC, 3);
    return host < 0 ? errno_map() : host;
}
static fd_t netlink_stub_socket(dword_t type, dword_t protocol) {
    if (protocol != NETLINK_ROUTE_)
        return ish_netlink_stub_enabled() ? _EPROTONOSUPPORT : _EAFNOSUPPORT;
    if ((type & SOCKET_TYPE_MASK) != SOCK_RAW_ && (type & SOCKET_TYPE_MASK) != SOCK_DGRAM_)
        return _ESOCKTNOSUPPORT;
    if (type & ~(SOCKET_TYPE_MASK | SOCK_NONBLOCK_ | SOCK_CLOEXEC_)) return _EINVAL;
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) < 0) return errno_map();
    struct fd *fd = adhoc_fd_create(&socket_fdops);
    if (fd == NULL) { close(sv[0]); close(sv[1]); return _ENOMEM; }
    fd->stat.mode = S_IFSOCK | 0666;
    fd->real_fd = sv[0];
    fd->socket.domain = AF_NETLINK_;
    fd->socket.type = type & SOCKET_TYPE_MASK;
    fd->socket.protocol = protocol;
    fd->socket.netlink_peer_fd = sv[1];
    lock(&netlink_lock);
    do { netlink_next_port++; } while (!netlink_next_port || netlink_port_used(netlink_next_port, NULL));
    fd->socket.netlink_port = netlink_next_port;
    list_add(&netlink_sockets, &fd->socket.netlink_link);
    unlock(&netlink_lock);
    // f_install closes fd (including both socketpair ends) on failure.
    return f_install(fd, type & ~SOCKET_TYPE_MASK);
}

static lock_t peer_lock = LOCK_INITIALIZER;
// AF_LOCAL stream peers find each other through a token connect() writes
// ahead of the data and accept() reads back. connect() must not wait for that
// accept(): Linux completes it on the listener's backlog alone, and a
// single-threaded event loop connecting to its own listener, or a server that
// serves one connection at a time, deadlocked with a client stuck in
// connect(). Tokens rather than fd pointers, so an accept() after the client
// closed finds nothing instead of a freed fd.
static struct list unix_pending_connects = {&unix_pending_connects, &unix_pending_connects};

// Options that are kept in the socket and not given to the host: hints about
// sending and waiting that Darwin has no name for, and that change nothing a
// program can see but what it reads back. The errors are Linux's.
static const struct sock_kept_option {
    dword_t level, option;
    int first; // what a new socket has
} sock_kept_options[] = {
    {SOL_SOCKET_, SO_PRIORITY_, 0},
    {IPPROTO_TCP, TCP_SYNCNT_, 6},
    {IPPROTO_TCP, TCP_LINGER2_, 60},
    {IPPROTO_TCP, TCP_DEFER_ACCEPT_, 0},
    {IPPROTO_TCP, TCP_WINDOW_CLAMP_, 0},
    {IPPROTO_TCP, TCP_QUICKACK_, 1},
    {IPPROTO_TCP, TCP_USER_TIMEOUT_, 0},
    {IPPROTO_TCP, TCP_FASTOPEN_, 0},
    {IPPROTO_TCP, TCP_FASTOPEN_CONNECT_, 0},
    {IPPROTO_IP, IP_MTU_DISCOVER_, 1},
    {IPPROTO_IP, IP_FREEBIND_, 0},
    {IPPROTO_IP, IP_BIND_ADDRESS_NO_PORT_, 0},
    {IPPROTO_IPV6, IPV6_MTU_DISCOVER_, 1},
    {IPPROTO_IPV6, IPV6_DONTFRAG_, 0},
};
#define SOCK_KEPT_OPTIONS (sizeof(sock_kept_options) / sizeof(sock_kept_options[0]))

// What a socket has been told of these, in fd->fs_data once there is any.
struct sock_kept {
    atomic_bool passcred; // SO_PASSCRED
    atomic_bool read_shut; // shutdown for reading, of a datagram socket
    atomic_uint set;
    atomic_int values[SOCK_KEPT_OPTIONS];
    // Of SOCK_SEQPACKET (see record_send): what was sent and not read yet, and
    // what the other end had left here when it was closed (peer_lock).
    lock_t record_send, record_receive;
    struct record_flow {
        char *rest; // of the last record, for which the host had no room
        size_t rest_len, rest_at;
        int unread; // records
    } sent, left;
    bool reset; // the other end was closed with records unread
};
static lock_t sock_kept_lock = LOCK_INITIALIZER;

static struct sock_kept *sock_kept_get(struct fd *sock, bool create) {
    lock(&sock_kept_lock);
    if (sock->fs_data == NULL && create)
        sock->fs_data = calloc(1, sizeof(struct sock_kept));
    struct sock_kept *kept = sock->fs_data;
    unlock(&sock_kept_lock);
    return kept;
}

// Whose messages are kept apart here (see record_send).
static bool sock_is_records(struct fd *sock) {
    return sock->socket.type == SOCK_SEQPACKET_ && sock->socket.domain == AF_LOCAL_;
}

static bool sock_passcred(struct fd *sock) {
    if (sock->socket.domain != AF_LOCAL_)
        return false;
    struct sock_kept *kept = sock_kept_get(sock, false);
    return kept != NULL && atomic_load(&kept->passcred);
}

// A datagram socket shut down for reading: a read that would wait ends with 0
// once nothing is left, though one that does not wait still gives EAGAIN, and
// poll calls it readable. An unconnected one is shut down too, by a call that
// fails with ENOTCONN, and Darwin then does nothing.
static bool sock_read_shut(struct fd *sock) {
    if (sock->socket.type != SOCK_DGRAM_)
        return false;
    struct sock_kept *kept = sock_kept_get(sock, false);
    return kept != NULL && atomic_load(&kept->read_shut);
}

// Set once any socket asks for the senders' credentials: until then no
// message has to carry them.
static atomic_bool scm_creds_wanted;

static int sock_kept_find(dword_t level, dword_t option) {
    for (unsigned i = 0; i < SOCK_KEPT_OPTIONS; i++)
        if (sock_kept_options[i].level == level && sock_kept_options[i].option == option)
            return (int) i;
    return -1;
}

// Whether the socket has options of the level, else the error Linux gives.
static int sock_kept_check(struct fd *sock, dword_t level) {
    int domain = sock->socket.domain;
    if (level == SOL_SOCKET_)
        return 0;
    if (domain == AF_LOCAL_)
        return _EOPNOTSUPP;
    bool fine = true;
    if (level == IPPROTO_TCP)
        fine = sock->socket.type == SOCK_STREAM_;
    else if (level == IPPROTO_IPV6)
        fine = domain == AF_INET6_;
    return fine ? 0 : _ENOPROTOOPT;
}

// Consumes the host fd on every path, including allocation failure. Keep
// construction separate from publication so callers can pin the original object.
static struct fd *sock_fd_alloc(int sock_fd, int domain, int type, int protocol) {
    struct fd *fd = adhoc_fd_create(&socket_fdops);
    if (fd == NULL) {
        close(sock_fd);
        return ERR_PTR(_ENOMEM);
    }
    // Each has a number of its own (socket:[N] in /proc/PID/fd).
    static atomic_uint last_inode = 1 << 20;
    fd->stat.mode = S_IFSOCK | 0777;
    fd->stat.inode = atomic_fetch_add(&last_inode, 1) + 1;
    fd->stat.nlink = 1;
    fd->stat.uid = current->euid;
    fd->stat.gid = current->egid;
    fd->stat.blksize = 4096;
    fd->real_fd = sock_fd;
    fd->socket.domain = domain;
    fd->socket.type = type & SOCKET_TYPE_MASK;
    fd->socket.protocol = protocol;
    fd->socket.netlink_peer_fd = -1;
    if (domain == AF_LOCAL_)
        cond_init(&fd->socket.unix_got_peer);
    if (sock_is_records(fd)) {
        struct sock_kept *kept = sock_kept_get(fd, true);
        if (kept == NULL) {
            fd_close(fd);
            return ERR_PTR(_ENOMEM);
        }
        lock_init(&kept->record_send);
        lock_init(&kept->record_receive);
    }
    return fd;
}

// Darwin gives an AF_LOCAL socket room for 8 KB (4 KB for datagrams, of at
// most 2 KB each), Linux for 208 KB: a program that sends as much as Linux
// takes before it reads would wait for ever, or be refused.
static void unix_host_room(int real_fd) {
#ifdef __APPLE__
    int size = 212992;
    setsockopt(real_fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
    setsockopt(real_fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
#else
    (void) real_fd;
#endif
}

static fd_t sock_fd_create(int sock_fd, int domain, int type, int protocol) {
    struct fd *fd = sock_fd_alloc(sock_fd, domain, type, protocol);
    if (IS_ERR(fd))
        return PTR_ERR(fd);
    // f_install consumes the reference even on failure.
    return f_install(fd, type & ~SOCKET_TYPE_MASK);
}

// The kind of socket asked for, as Linux checks it: *type and *protocol are
// changed to what is asked of the host.
static int sock_kind_check(dword_t domain, dword_t *type, dword_t *protocol) {
    if (*type & ~(SOCKET_TYPE_MASK | SOCK_NONBLOCK_ | SOCK_CLOEXEC_))
        return _EINVAL;
    dword_t kind = *type & SOCKET_TYPE_MASK;
    if (kind == 0 || kind > 10)
        return _EINVAL;
    if (domain == AF_LOCAL_) {
        if (*protocol != 0 && *protocol != PF_LOCAL_)
            return _EPROTONOSUPPORT;
        *protocol = 0;
        if (kind == SOCK_RAW_) {
            kind = SOCK_DGRAM_;
            *type = (*type & ~SOCKET_TYPE_MASK) | kind;
        }
        return kind == SOCK_STREAM_ || kind == SOCK_DGRAM_ || kind == SOCK_SEQPACKET_ ? 0 : _ESOCKTNOSUPPORT;
    }
    if (kind != SOCK_STREAM_ && kind != SOCK_DGRAM_ && kind != SOCK_RAW_)
        return _ESOCKTNOSUPPORT;
    if (kind == SOCK_RAW_ && *protocol == 0)
        return _EPROTONOSUPPORT;
    if (sock_type_to_real(kind, *protocol) < 0)
        return _EPROTONOSUPPORT;
    return 0;
}

int_t sys_socket(dword_t domain, dword_t type, dword_t protocol) {
    STRACE("socket(%d, %d, %d)", domain, type, protocol);
    if (domain == AF_NETLINK_)
        return netlink_stub_socket(type, protocol);
    int real_domain = sock_family_to_real(domain);
    if (real_domain < 0)
        return _EAFNOSUPPORT;
    int kind_err = sock_kind_check(domain, &type, &protocol);
    if (kind_err < 0)
        return kind_err;
    int real_type = sock_type_to_real(type, protocol);
    if (real_type < 0)
        return _EINVAL;

    // this hack makes mtr work
    if ((type & SOCKET_TYPE_MASK) == SOCK_RAW_ && protocol == IPPROTO_RAW)
        protocol = IPPROTO_ICMP;

    int sock = socket(real_domain, real_type, protocol);
    if (sock < 0)
        return errno_map();

#ifdef __APPLE__
    if (domain == AF_INET_ && (type & SOCKET_TYPE_MASK) == SOCK_DGRAM_) {
        // in some cases, such as ICMP, datagram sockets on mac can default to
        // including the IP header like raw sockets
        int one = 1;
        setsockopt(sock, IPPROTO_IP, IP_STRIPHDR, &one, sizeof(one));
    }
#endif

    if (domain == AF_LOCAL_)
        unix_host_room(sock);
#ifdef __APPLE__
    // Darwin sends no datagram larger than this buffer, which holds 9216 bytes
    // at first. The largest is 65507, and Linux's buffer holds it.
    if (domain != AF_LOCAL_ && real_type == SOCK_DGRAM) {
        int size = 212992;
        setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
    }
#endif
    return sock_fd_create(sock, domain, type, protocol);
}

static void inode_release_if_exist(struct inode_data *inode) {
    if (inode != NULL)
        inode_release(inode);
}

// The socket with a reference held, or NULL: declare with FD_REF. A call
// blocked on the socket keeps it (and its host descriptor) open when another
// thread closes the guest descriptor, as on Linux, until the call returns.
static struct fd *sock_getfd(fd_t sock_fd) {
    struct fd *sock = f_get_retained(sock_fd);
    if (sock != NULL && sock->ops != &socket_fdops) {
        fd_close(sock);
        return NULL;
    }
    return sock;
}

// Why sock_getfd found nothing.
static int sock_missing(fd_t fd_no) {
    struct fd *fd FD_REF = f_get_retained(fd_no);
    return fd == NULL || (fd->flags & O_PATH_) ? _EBADF : _ENOTSOCK;
}

// Darwin says ENOTCONN of a TCP socket without a peer, Linux EPIPE; and Darwin
// says it of one whose connection the device's sleep has ended, which is
// ECONNRESET (sock_translate_err).
static void sock_send_unconnected(struct fd *sock) {
    if (errno != ENOTCONN || sock->socket.type != SOCK_STREAM_ || sock->socket.domain == AF_LOCAL_)
        return;
    struct sockaddr_storage peer;
    socklen_t len = sizeof(peer);
    bool ended = getpeername(sock->real_fd, (struct sockaddr *) &peer, &len) < 0 && errno == EINVAL;
    errno = ended ? ECONNRESET : EPIPE;
}

static long sock_get_timeout_ms(int real_fd, int optname);
static long monotonic_ms(void);
static int sock_wait_for(struct fd *sock, short events, int timeout_opt);
static bool sock_wait_over(void);
static bool sock_listening(struct fd *sock);

static bool sock_is_tcp(struct fd *sock) {
    return sock->socket.type == SOCK_STREAM_ &&
        (sock->socket.domain == AF_INET_ || sock->socket.domain == AF_INET6_);
}

// Whether a wait of the current thread must end: for a signal, or as its
// process ends or has given it up.
static bool sock_wait_over(void) {
    if (current->exiting || current->group->doing_group_exit)
        return true;
    struct sighand *sighand = current->sighand;
    if (sighand == NULL)
        return true;
    lock(&sighand->lock);
    bool pending = task_signal_pending(current);
    unlock(&sighand->lock);
    return pending;
}

// One wait of sock_host_wait, with SIGUSR1 let in by waiting.
static int sock_host_wait_once(int fd, bool writes, const struct timespec *timeout, const sigset_t *waiting) {
#ifdef __APPLE__
    // There is no ppoll; and descriptors go past FD_SETSIZE.
    int32_t few[FD_SETSIZE / 32] = {0}, *set = few;
    if (fd >= FD_SETSIZE && (set = calloc(fd / 32 + 1, sizeof(*set))) == NULL)
        return ENOMEM;
    set[fd / 32] |= (int32_t) (1u << (fd % 32));
    int ready = pselect(fd + 1, writes ? NULL : (fd_set *) set, writes ? (fd_set *) set : NULL, NULL,
            timeout, waiting);
    int err = ready > 0 ? 0 : ready == 0 ? EAGAIN : errno;
    if (set != few)
        free(set);
    return err;
#else
    struct pollfd wanted = {.fd = fd, .events = writes ? POLLOUT : POLLIN};
    struct timespec left = timeout != NULL ? *timeout : (struct timespec) {0};
    int ready = (int) syscall(SYS_ppoll, &wanted, 1, timeout != NULL ? &left : NULL, waiting, 8L);
    return ready > 0 ? 0 : ready == 0 ? EAGAIN : errno;
#endif
}

// Before a host call on a socket that would wait: waits until the socket is
// ready, a signal is there, or the time of timeout_opt is over. SIGUSR1 is kept
// back but for the wait itself: one that came between a look for signals and a
// host call that waits was lost, and a program told to end stayed in the call.
// Returns 0, or EINTR, EAGAIN or another error code of the host. A socket with
// another host socket behind it now (net.listen off, or shutdown of a
// listener, for which accepts) is ready: the call has the answer.
static int sock_host_wait(struct fd *sock, bool writes, bool accepts, int timeout_opt) {
    sigset_t usr1, old, waiting;
    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &usr1, &old);
    waiting = old;
    sigdelset(&waiting, SIGUSR1);
    long limit_ms = sock_get_timeout_ms(sock->real_fd, timeout_opt), start_ms = limit_ms > 0 ? monotonic_ms() : 0;
    int err;
    current->blocking = true;
    for (;;) {
        if (sock_wait_over()) {
            err = EINTR;
            break;
        }
        if (sock_revoked(sock) || (accepts && !sock_listening(sock))) {
            err = 0;
            break;
        }
        // Being cut off sends no signal, so such a socket is looked at again.
        long wait_ms = sock->socket.listen_exposed ? 1000 : -1;
        if (limit_ms > 0) {
            long left_ms = start_ms + limit_ms - monotonic_ms();
            if (left_ms <= 0) {
                err = EAGAIN;
                break;
            }
            if (wait_ms < 0 || left_ms < wait_ms)
                wait_ms = left_ms;
        }
        struct timespec timeout = {wait_ms / 1000, wait_ms % 1000 * 1000000};
        err = sock_host_wait_once(sock->real_fd, writes, wait_ms >= 0 ? &timeout : NULL, &waiting);
        if (err != EAGAIN)
            break;
    }
    current->blocking = false;
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    return err;
}

static bool sock_host_waits(struct fd *sock) {
    int flags = fcntl(sock->real_fd, F_GETFL);
    return flags >= 0 && !(flags & O_NONBLOCK);
}

// Darwin refuses an AF_LOCAL datagram with ENOBUFS when its receiver has no
// room, whether or not the sender may wait. Linux waits for the room, or says
// EAGAIN. The host tells nobody when there is room: this looks again every
// millisecond. True: send again; else errno says why not. since is 0 at first.
static bool sock_send_again(struct fd *sock, dword_t flags, long *since) {
#ifdef __APPLE__
    if (errno != ENOBUFS || sock->socket.domain != AF_LOCAL_)
        return false;
    int host_flags = fcntl(sock->real_fd, F_GETFL);
    if ((flags & MSG_DONTWAIT_) || (host_flags >= 0 && host_flags & O_NONBLOCK)) {
        errno = EAGAIN;
        return false;
    }
    long now = monotonic_ms(), limit = sock_get_timeout_ms(sock->real_fd, SO_SNDTIMEO);
    if (*since == 0)
        *since = now;
    if (limit > 0 && now - *since >= limit) {
        errno = EAGAIN;
        return false;
    }
    const struct timespec pause = {0, 1000000};
    nanosleep(&pause, NULL);
    if (sock_wait_over()) {
        errno = EINTR;
        return false;
    }
    return true;
#else
    (void) sock, (void) flags, (void) since;
    return false;
#endif
}

// Tells the host not to wait for this send. Darwin has MSG_DONTWAIT for
// receives only; its MSG_NBIO, which its headers do not show, is for both.
#ifdef __APPLE__
#define HOST_MSG_NOW 0x20000
#else
#define HOST_MSG_NOW MSG_DONTWAIT
#endif

// SOCK_SEQPACKET. Darwin has no such Unix socket, so the host socket is a
// stream on both hosts and the records are kept apart here: each goes with its
// length in front. What the host has no room for stays with the sender
// (record_flow.rest), where the reader takes it, so that a record is always sent
// whole and neither side waits in the middle of one. Until then the sender
// counts as full. The lengths are read under record_receive, and written under
// record_send; both come before peer_lock.

#define SEND_RECORD_MAX_ 212960 // what the buffer of a new socket takes on Linux

static void record_rest_free(struct record_flow *flow) {
    free(flow->rest);
    flow->rest = NULL;
    flow->rest_len = flow->rest_at = 0;
}

// Where what this socket receives is accounted for: at the other end, or in
// the socket itself once that is closed. With peer_lock held.
static struct record_flow *record_source(struct fd *sock) {
    struct fd *peer = sock->socket.unix_peer;
    return peer != NULL ? &((struct sock_kept *) peer->fs_data)->sent : &((struct sock_kept *) sock->fs_data)->left;
}

// A socket is closed: the other end keeps what it has not read. With peer_lock
// held, before the two are parted.
static void record_close(struct fd *sock) {
    struct sock_kept *kept = sock->fs_data;
    struct fd *peer = sock->socket.unix_peer;
    // What this socket has not read is lost: the other end is told once,
    // before it reads what is left for it.
    if (peer != NULL && record_source(sock)->unread > 0)
        ((struct sock_kept *) peer->fs_data)->reset = true;
    if (peer != NULL)
        ((struct sock_kept *) peer->fs_data)->left = kept->sent;
    else
        record_rest_free(&kept->sent);
    record_rest_free(&kept->left);
}

// sendmsg of one record from one buffer. It does not wait: EAGAIN.
static ssize_t record_send(struct fd *sock, const struct msghdr *message, int real_flags) {
    struct sock_kept *kept = sock->fs_data;
    size_t size = message->msg_iovlen != 0 ? message->msg_iov[0].iov_len : 0;
    uint32_t length = (uint32_t) size;
    if (real_flags & MSG_OOB) {
        errno = EOPNOTSUPP;
        return -1;
    }
    if (size > SEND_RECORD_MAX_) {
        errno = EMSGSIZE;
        return -1;
    }
    // Room for what may be left over, had before anything is sent.
    char *rest = malloc(sizeof(length) + size);
    if (rest == NULL) {
        errno = ENOBUFS;
        return -1;
    }
    struct iovec parts[2] = {{&length, sizeof(length)}, {size != 0 ? message->msg_iov[0].iov_base : NULL, size}};
    struct msghdr msg = *message;
    msg.msg_name = NULL; // the connection has its peer
    msg.msg_namelen = 0;
    msg.msg_iov = parts;
    msg.msg_iovlen = size != 0 ? 2 : 1;

    lock(&kept->record_send);
    lock(&peer_lock);
    bool full = kept->sent.rest != NULL;
    unlock(&peer_lock);
    ssize_t sent = -1;
    errno = EAGAIN;
    if (!full)
        sent = sendmsg(sock->real_fd, &msg, (real_flags & ~MSG_DONTWAIT) | HOST_MSG_NOW);
    int error = errno;
    if (sent >= 0) {
        size_t left = sizeof(length) + size - (size_t) sent;
        lock(&peer_lock);
        kept->sent.unread++;
        if (left != 0) {
            memcpy(rest, &length, sizeof(length));
            if (size != 0)
                memcpy(rest + sizeof(length), parts[1].iov_base, size);
            kept->sent.rest = rest;
            kept->sent.rest_at = (size_t) sent;
            kept->sent.rest_len = sizeof(length) + size;
            rest = NULL;
        }
        unlock(&peer_lock);
    }
    unlock(&kept->record_send);
    free(rest);
    errno = error;
    return sent < 0 ? -1 : (ssize_t) size;
}

// The next bytes of a record that has begun to arrive, which are in the host
// socket or with the sender, or about to be with it. False if they are gone.
static bool record_take(struct fd *sock, char *buf, size_t size) {
    for (int tries = 0; size != 0;) {
        ssize_t got = recv(sock->real_fd, buf, size, MSG_DONTWAIT);
        if (got <= 0) {
            if (got < 0 && errno == EINTR)
                continue;
            lock(&peer_lock);
            struct record_flow *source = record_source(sock);
            got = 0;
            if (source->rest != NULL) {
                size_t left = source->rest_len - source->rest_at;
                got = (ssize_t) (left < size ? left : size);
                memcpy(buf, source->rest + source->rest_at, (size_t) got);
                source->rest_at += (size_t) got;
                if (source->rest_at == source->rest_len)
                    record_rest_free(source);
            }
            unlock(&peer_lock);
            if (got == 0) {
                // The sender is between its host call and the lines after it.
                if (++tries > 2000)
                    return false;
                const struct timespec pause = {0, 1000000};
                nanosleep(&pause, NULL);
                continue;
            }
        }
        buf += got;
        size -= (size_t) got;
    }
    return true;
}

// recvmsg of one record. It does not wait: EAGAIN.
static ssize_t record_receive(struct fd *sock, struct msghdr *msg, int flags) {
    struct sock_kept *kept = sock->fs_data;
    if (flags & MSG_OOB) {
        errno = EOPNOTSUPP;
        return -1;
    }
    size_t room = 0;
    for (size_t i = 0; i < (size_t) msg->msg_iovlen; i++)
        room += msg->msg_iov[i].iov_len;
    char *buf = NULL;
    uint32_t length;
    lock(&kept->record_receive);
    lock(&peer_lock);
    bool reset = kept->reset;
    kept->reset = false;
    unlock(&peer_lock);
    ssize_t res = -1;
    if (reset) {
        // The host may have the same to say, but after the data.
        int error;
        socklen_t error_len = sizeof(error);
        getsockopt(sock->real_fd, SOL_SOCKET, SO_ERROR, &error, &error_len);
        errno = ECONNRESET;
        goto nothing;
    }
    res = recv(sock->real_fd, &length, sizeof(length), MSG_PEEK | MSG_DONTWAIT);
    if (res <= 0) {
        // A Unix stream that is not connected says EINVAL on Linux.
        if (res < 0 && errno == EINVAL)
            errno = ENOTCONN;
        goto nothing;
    }
    res = -1;
    // The length is the first of what is sent, and never comes in parts.
    if (length > SEND_RECORD_MAX_) {
        errno = ECONNRESET;
        goto nothing;
    }
    size_t wanted = length < room ? length : room, whole = sizeof(length) + wanted;
    buf = malloc(whole);
    if (buf == NULL) {
        errno = ENOMEM;
        goto nothing;
    }
    // The control data comes with the first bytes.
    struct iovec to = {buf, whole};
    struct msghdr first = *msg;
    first.msg_iov = &to;
    first.msg_iovlen = 1;
    do {
        res = recvmsg(sock->real_fd, &first, (flags & MSG_PEEK) | MSG_DONTWAIT);
    } while (res < 0 && errno == EINTR);
    if (res <= 0)
        goto nothing;
    size_t got = (size_t) res;
    if (flags & MSG_PEEK) {
        int waiting = 0;
        if (got < whole && ioctl(sock->real_fd, FIONREAD, &waiting) == 0 && (size_t) waiting == got) {
            lock(&peer_lock);
            struct record_flow *source = record_source(sock);
            if (source->rest != NULL) {
                size_t left = source->rest_len - source->rest_at, more = whole - got;
                more = left < more ? left : more;
                memcpy(buf + got, source->rest + source->rest_at, more);
                got += more;
            }
            unlock(&peer_lock);
        }
        // A Linux host shows no more than the first part of a large record
        // that has descriptors with it.
        if (got < whole)
            wanted = got > sizeof(length) ? got - sizeof(length) : 0;
    } else {
        bool fine = record_take(sock, buf + got, whole - got);
        // What does not fit is dropped.
        char dropped[4096];
        for (size_t left = length - wanted; fine && left != 0;) {
            size_t some = left < sizeof(dropped) ? left : sizeof(dropped);
            fine = record_take(sock, dropped, some);
            left -= some;
        }
        lock(&peer_lock);
        struct record_flow *source = record_source(sock);
        source->unread--; // maybe before the sender has counted it
        unlock(&peer_lock);
        if (!fine)
            length = (uint32_t) (wanted = 0);
    }
    unlock(&kept->record_receive);

    size_t at = 0;
    for (size_t i = 0; i < (size_t) msg->msg_iovlen && at < wanted; i++) {
        size_t some = msg->msg_iov[i].iov_len < wanted - at ? msg->msg_iov[i].iov_len : wanted - at;
        memcpy(msg->msg_iov[i].iov_base, buf + sizeof(length) + at, some);
        at += some;
    }
    free(buf);
    msg->msg_namelen = first.msg_namelen;
    msg->msg_controllen = first.msg_controllen;
    msg->msg_flags = first.msg_flags | (length > room ? MSG_TRUNC : 0);
    return flags & MSG_TRUNC ? (ssize_t) length : (ssize_t) wanted;

nothing:;
    int error = errno;
    unlock(&kept->record_receive);
    free(buf);
    msg->msg_namelen = 0;
    msg->msg_controllen = 0;
    msg->msg_flags = 0;
    errno = error;
    return res;
}

// The bytes of all records that wait to be read, without their lengths.
static int record_waiting(struct fd *sock) {
    int waiting = 0;
    if (ioctl(sock->real_fd, FIONREAD, &waiting) < 0)
        return errno_map();
    lock(&peer_lock);
    struct record_flow *source = record_source(sock);
    waiting += (int) (source->rest_len - source->rest_at);
    waiting -= source->unread * (int) sizeof(uint32_t);
    unlock(&peer_lock);
    return waiting > 0 ? waiting : 0;
}

// The host's sendmsg, with the wait for room made here, where no signal is
// lost. What is sent of a stream before a signal or an error comes is the
// result, as on Linux.
static ssize_t host_sendmsg(struct fd *sock, const struct msghdr *message, int real_flags, dword_t flags) {
    struct msghdr msg = *message;
    struct iovec rest = msg.msg_iovlen != 0 ? msg.msg_iov[0] : (struct iovec) {0};
    assert(msg.msg_iovlen <= 1);
    msg.msg_iov = &rest;
    ssize_t done = 0;
    long since = 0, full_since = 0;
    for (;;) {
        ssize_t res = sock_is_records(sock) ? record_send(sock, &msg, real_flags) :
            sendmsg(sock->real_fd, &msg, (real_flags & ~MSG_DONTWAIT) | HOST_MSG_NOW);
        if (res >= 0) {
            done += res;
            if ((size_t) res >= rest.iov_len)
                return done;
            rest.iov_base = (char *) rest.iov_base + res;
            rest.iov_len -= (size_t) res;
            // The control data went with the first part.
            msg.msg_control = NULL;
            msg.msg_controllen = 0;
            full_since = 0;
            continue;
        }
        if (errno == EINTR && !sock_wait_over())
            continue;
        if (sock_send_again(sock, flags, &since))
            continue;
        if ((errno == EAGAIN || errno == EWOULDBLOCK) && !(flags & MSG_DONTWAIT_) && sock_host_waits(sock)) {
            // The socket can have room when the one a datagram is for has none:
            // the wait below is over at once then, so this makes a pause.
            long limit = sock_get_timeout_ms(sock->real_fd, SO_SNDTIMEO), now = monotonic_ms();
            if (full_since != 0) {
                if (limit > 0 && now - full_since >= limit) {
                    errno = EAGAIN;
                    return done > 0 ? done : -1;
                }
                const struct timespec pause = {0, 1000000};
                nanosleep(&pause, NULL);
            } else {
                full_since = now;
            }
            errno = sock_host_wait(sock, true, false, SO_SNDTIMEO);
            if (errno == 0 && sock_revoked(sock))
                errno = ENETDOWN;
            if (errno == 0)
                continue;
        }
        return done > 0 ? done : -1;
    }
}

static ssize_t host_send(struct fd *sock, const void *buf, size_t size, int real_flags, dword_t flags,
        void *addr, socklen_t addr_len) {
    struct iovec data = {(void *) buf, size};
    struct msghdr msg = {.msg_name = addr, .msg_namelen = addr_len, .msg_iov = &data, .msg_iovlen = 1};
    return host_sendmsg(sock, &msg, real_flags, flags);
}

// A call that sent data failed: errno_map, but the signal a broken pipe
// brings goes only to the sender on a stream that did not turn it off.
static int sock_send_errno(struct fd *sock, dword_t flags) {
    sock_send_unconnected(sock);
    if (errno == EAGAIN)
        sock->async_full = true;
    if ((flags & MSG_NOSIGNAL_) || sock->socket.type == SOCK_DGRAM_)
        return err_map(errno);
    return errno_map();
}

// Bound AF_LOCAL sockets, by the number in their host socket's name: a peer's
// address from the host is turned back into the name the guest knows.
static struct list unix_bound = {&unix_bound, &unix_bound};
static lock_t unix_bound_lock = LOCK_INITIALIZER;

// One bind() of a socket at a time: a name is given once.
static bool unix_bind_begin(struct fd *sock) {
    lock(&unix_bound_lock);
    bool first = !sock->socket.unix_binding;
    sock->socket.unix_binding = true;
    unlock(&unix_bound_lock);
    return first;
}
static void unix_bind_end(struct fd *sock) {
    lock(&unix_bound_lock);
    sock->socket.unix_binding = false;
    unlock(&unix_bound_lock);
}

static void unix_bound_add(struct fd *sock, uint32_t id) {
    lock(&unix_bound_lock);
    sock->socket.unix_id = id;
    list_add(&unix_bound, &sock->socket.unix_bound_link);
    unlock(&unix_bound_lock);
}

static void unix_bound_remove(struct fd *sock) {
    lock(&unix_bound_lock);
    if (sock->socket.unix_id != 0) {
        list_remove(&sock->socket.unix_bound_link);
        sock->socket.unix_id = 0;
    }
    unlock(&unix_bound_lock);
}

static uint32_t unix_socket_next_id() {
    static uint32_t next_id = 0;
    static lock_t next_id_lock = LOCK_INITIALIZER;
    lock(&next_id_lock);
    uint32_t id = ++next_id;
    unlock(&next_id_lock);
    return id;
}

static int unix_socket_get(const char *path_raw, struct fd *bind_fd, uint32_t *socket_id) {
    char path[MAX_PATH];
    // bind() makes a new name: a link there is a name in use, wherever it
    // leads.
    int follow = bind_fd != NULL ? N_SYMLINK_NOFOLLOW : N_SYMLINK_FOLLOW;
    int err = path_normalize(AT_PWD, path_raw, path, follow);
    if (err < 0)
        return err;
    struct mount *mount = find_mount_and_trim_path(path);
    struct statbuf stat;
    err = mount->fs->stat(mount, path, &stat);

    // If bind was called, there are some funny semantics.
    if (bind_fd != NULL) {
        // If the file exists, fail.
        if (err == 0) {
            err = _EADDRINUSE;
            goto out;
        }
        // If the file can't be found, try to create it as a socket.
        if (err < 0) {
            mode_t_ mode = 0777;
            struct fs_info *fs = current->fs;
            lock(&fs->lock);
            mode &= ~fs->umask;
            unlock(&fs->lock);
            // As mknod does it: in a directory the caller may write to, on a
            // mount that stays writable meanwhile (EROFS), and inotify hears
            // of it. EPERM where the file system holds none (/dev/pts).
            err = generic_mknodat_excl(AT_PWD, path_raw, S_IFSOCK | mode, 0);
            // On Linux a name that /proc has not is not even looked for there.
            if (err == _EPERM && mount->fs == &procfs)
                err = _ENOENT;
            // Made by someone else since the lookup.
            if (err == _EEXIST)
                err = _EADDRINUSE;
            if (err < 0)
                goto out;
            err = mount->fs->stat(mount, path, &stat);
            if (err < 0)
                goto out;
        }
    }

    // If something other than bind was called, just do the obvious thing and
    // fail if stat failed.
    if (bind_fd == NULL && err < 0)
        goto out;

    // Connecting and sending take write permission on the socket.
    if (bind_fd == NULL && (err = access_check(&stat, AC_W)) < 0)
        goto out;
    if (!S_ISSOCK(stat.mode)) {
        err = _ECONNREFUSED;
        goto out;
    }

    // Look up the socket ID for the inode number.
    struct inode_data *inode = inode_get(mount, stat.inode);
    if (inode == NULL) {
        err = _ENOMEM;
        goto out;
    }
    lock(&inode->lock);
    if (inode->socket_id == 0)
        inode->socket_id = unix_socket_next_id();
    unlock(&inode->lock);
    *socket_id = inode->socket_id;

    mount_release(mount);
    if (bind_fd != NULL)
        bind_fd->socket.unix_name_inode = inode;
    else
        inode_release(inode);
    return 0;

out:
    mount_release(mount);
    return err;
}

const char *sock_tmp_prefix = "/tmp/ishsock";

// The abstract socket namespace is a lot simpler than it sounds: if the first
// byte of the path is a null byte, then the bytes after it, all of them, are
// looked up in this hashtable instead of the filesystem. The name is taken by
// the socket bound to it, until that is closed.

struct unix_abstract {
    uint32_t hash;
    uint32_t socket_id;
    struct list links;
    size_t len;
    char name[SOCKADDR_DATA_MAX];
};
#define ABSTRACT_HASH_SIZE 1024
static struct list abstract_hash[ABSTRACT_HASH_SIZE];
static lock_t unix_abstract_lock = LOCK_INITIALIZER;

static int unix_abstract_get(const char *name, size_t len, struct fd *bind_fd, uint32_t *socket_id) {
    uint32_t hash = 5381; // Dan Bernstein's simple and decently effective one
    for (size_t i = 0; i < len; i++)
        hash = 33 * hash ^ (uint8_t) name[i];
    lock(&unix_abstract_lock);
    struct unix_abstract *tmp;
    struct unix_abstract *sock = NULL;
    struct list *bucket = &abstract_hash[hash % ABSTRACT_HASH_SIZE];
    if (list_null(bucket))
        list_init(bucket);
    list_for_each_entry(bucket, tmp, links) {
        if (tmp->hash == hash && tmp->len == len && memcmp(tmp->name, name, len) == 0) {
            sock = tmp;
            break;
        }
    }

    int err = 0;
    if (bind_fd == NULL) {
        if (sock == NULL)
            err = _ECONNREFUSED;
    } else if (sock != NULL) {
        err = _EADDRINUSE;
    } else {
        sock = malloc(sizeof(struct unix_abstract));
        if (sock == NULL) {
            err = _ENOMEM;
        } else {
            sock->hash = hash;
            sock->len = len;
            memcpy(sock->name, name, len);
            sock->socket_id = unix_socket_next_id();
            list_add(bucket, &sock->links);
            bind_fd->socket.unix_name_abstract = sock;
        }
    }
    if (err == 0)
        *socket_id = sock->socket_id;
    unlock(&unix_abstract_lock);
    return err;
}

static int unix_host_path(char *path, size_t size, uint32_t id) {
    int len = snprintf(path, size, "%s%d.%u", sock_tmp_prefix, getpid(), id);
    return len < 0 || (size_t) len >= size ? _ENAMETOOLONG : len;
}

static void unix_abstract_release(struct unix_abstract *name) {
    lock(&unix_abstract_lock);
    list_remove(&name->links);
    unlock(&unix_abstract_lock);
    // Nothing leads to the host socket any more.
    char path[sizeof(((struct sockaddr_un *) NULL)->sun_path)];
    if (unix_host_path(path, sizeof(path), name->socket_id) >= 0)
        unlink(path);
    free(name);
}

// The number in the name of a host socket of ours (unix_host_path), or 0.
static uint32_t unix_id_from_host(const struct sockaddr_un *host, uint_t host_len) {
    if (host_len <= offsetof(struct sockaddr_un, sun_path))
        return 0;
    char path[sizeof(host->sun_path) + 1] = {0};
    size_t path_len = host_len - offsetof(struct sockaddr_un, sun_path);
    memcpy(path, host->sun_path, path_len < sizeof(host->sun_path) ? path_len : sizeof(host->sun_path));
    const char *dot = strrchr(path, '.');
    if (strncmp(path, sock_tmp_prefix, strlen(sock_tmp_prefix)) != 0 || dot == NULL)
        return 0;
    return (uint32_t) strtoul(dot + 1, NULL, 10);
}

// Whether the socket with that host name is of another type than the one that
// connects or sends to it: EPROTOTYPE, where the host may say something else.
static bool unix_type_differs(struct fd *sock, const void *host, uint_t host_len) {
    uint32_t id = sock->socket.domain == AF_LOCAL_ ? unix_id_from_host(host, host_len) : 0;
    if (id == 0)
        return false;
    bool differs = false;
    lock(&unix_bound_lock);
    struct fd *other;
    list_for_each_entry(&unix_bound, other, socket.unix_bound_link) {
        if (other->socket.unix_id == id) {
            differs = other->socket.type != sock->socket.type;
            break;
        }
    }
    unlock(&unix_bound_lock);
    return differs;
}

// The guest's name for the host address of an AF_LOCAL socket, into addr;
// returns its length. Without a name that is the family alone.
static uint_t unix_name_from_host(const struct sockaddr_un *host, uint_t host_len, struct sockaddr_max_ *addr) {
    uint32_t id = unix_id_from_host(host, host_len);
    addr->family = PF_LOCAL_;
    uint_t len = offsetof(struct sockaddr_max_, data);
    if (id == 0)
        return len;
    lock(&unix_bound_lock);
    struct fd *sock;
    list_for_each_entry(&unix_bound, sock, socket.unix_bound_link) {
        if (sock->socket.unix_id == id) {
            memcpy(addr->data, sock->socket.unix_name, sock->socket.unix_name_len);
            len += sock->socket.unix_name_len;
            break;
        }
    }
    unlock(&unix_bound_lock);
    return len;
}

// bind of a socket that has a name: Linux makes the new name first, so one
// that is in use or cannot be made is told before EINVAL.
static int unix_bind_again(const char *path_raw) {
    char path[MAX_PATH];
    int err = path_normalize(AT_PWD, path_raw, path, N_SYMLINK_NOFOLLOW | N_PARENT_DIR_WRITE);
    if (err < 0)
        return err;
    struct mount *mount = find_mount_and_trim_path(path);
    struct statbuf stat;
    err = mount->fs->stat(mount, path, &stat);
    mount_release(mount);
    return err == 0 ? _EADDRINUSE : _EINVAL;
}


static int sockaddr_read_bind(addr_t sockaddr_addr, void *sockaddr, uint_t *sockaddr_len, struct fd *bind_fd) {
    // Make sure we can read things without overflowing buffers
    if (*sockaddr_len < 2)
        return _EINVAL;
    if (*sockaddr_len > sizeof(struct sockaddr_max_))
        return _EINVAL;

    if (user_read(sockaddr_addr, sockaddr, *sockaddr_len))
        return _EFAULT;
    struct sockaddr *real_addr = sockaddr;
    struct sockaddr_ *fake_addr = sockaddr;
    uint16_t family = fake_addr->family;
    // bind() takes the wildcard address without a family.
    if (family == 0 && bind_fd != NULL && bind_fd->socket.domain == AF_INET_ &&
            *sockaddr_len >= sizeof(struct sockaddr_in) &&
            ((struct sockaddr_in *) sockaddr)->sin_addr.s_addr == INADDR_ANY)
        family = AF_INET_;
    if (bind_fd != NULL && family != bind_fd->socket.domain)
        return bind_fd->socket.domain == AF_LOCAL_ ? _EINVAL : _EAFNOSUPPORT;
    real_addr->sa_family = sock_family_to_real(family);

    switch (real_addr->sa_family) {
        case PF_INET:
            if (*sockaddr_len < sizeof(struct sockaddr_in))
                return _EINVAL;
            break;
        case PF_INET6:
            if (*sockaddr_len < sizeof(struct sockaddr_in6))
                return _EINVAL;
            break;

        case PF_LOCAL: {
            // First pull out the path, being careful to not overflow anything.
            char path[SOCKADDR_DATA_MAX + 1];
            size_t path_size = *sockaddr_len - offsetof(struct sockaddr_, data);
            memcpy(path, fake_addr->data, path_size);
            path[path_size] = '\0';
            // A name in the filesystem ends at its null byte.
            if (path[0] != '\0')
                path_size = strlen(path) < sizeof(fake_addr->data) ? strlen(path) + 1 : strlen(path);
            // A name is given once.
            if (bind_fd != NULL && bind_fd->socket.unix_name_len != 0)
                return path_size != 0 && path[0] != '\0' ? unix_bind_again(path) : _EINVAL;

            uint32_t socket_id;
            int err;
            if (path_size == 0 && bind_fd != NULL) {
                // bind() without a name picks an abstract one.
                static _Atomic uint32_t next_auto;
                do {
                    snprintf(path + 1, 6, "%05x", atomic_fetch_add(&next_auto, 1) & 0xfffff);
                    path_size = 6;
                    err = unix_abstract_get(path + 1, path_size - 1, bind_fd, &socket_id);
                } while (err == _EADDRINUSE);
            } else if (path_size == 0) {
                return _EINVAL;
            } else if (path[0] != '\0') {
                STRACE(" unix socket %s", path);
                err = unix_socket_get(path, bind_fd, &socket_id);
            } else {
                STRACE(" unix abstract socket %s", path + 1);
                err = unix_abstract_get(path + 1, path_size - 1, bind_fd, &socket_id);
            }
            if (err < 0)
                return err;
            if (bind_fd != NULL) {
                bind_fd->socket.unix_name_len = path_size;
                memcpy(bind_fd->socket.unix_name, path, path_size);
                unix_bound_add(bind_fd, socket_id);
            }

            struct sockaddr_un *real_addr_un = sockaddr;
            int path_len = unix_host_path(real_addr_un->sun_path, sizeof(real_addr_un->sun_path), socket_id);
            if (path_len < 0)
                return path_len;
            // The call to real bind will fail if the backing socket already
            // exists from a previous run or something. We already checked that
            // the fake file doesn't exist in unix_socket_get, so try a simple
            // solution.
            if (bind_fd != NULL)
                unlink(real_addr_un->sun_path);
            *sockaddr_len = offsetof(struct sockaddr_un, sun_path) + path_len;
            break;
        }
        default:
            return _EINVAL;
    }
    return 0;
}

static int sockaddr_read(addr_t sockaddr_addr, void *sockaddr, uint_t *sockaddr_len) {
    return sockaddr_read_bind(sockaddr_addr, sockaddr, sockaddr_len, NULL);
}

static int sockaddr_write(addr_t sockaddr_addr, void *sockaddr, uint_t buffer_len, uint_t *sockaddr_len) {
    // No address was returned (a connected stream socket): the buffer was
    // never written, so nothing in it may be read or copied.
    if (*sockaddr_len == 0)
        return 0;
    struct sockaddr *real_addr = sockaddr;
    struct sockaddr_ *fake_addr = sockaddr;
    struct sockaddr_max_ local;
    fake_addr->family = sock_family_from_real(real_addr->sa_family);
    switch (fake_addr->family) {
        case PF_LOCAL_:
            *sockaddr_len = unix_name_from_host(sockaddr, *sockaddr_len, &local);
            sockaddr = &local;
            break;
        case PF_INET_:
        case PF_INET6_:
            break;
        default:
            return _EINVAL;
    }

    if (buffer_len > *sockaddr_len)
        buffer_len = *sockaddr_len;
    // The address is supposed to be truncated if the specified length is too
    // short, instead of returning an error.
    if (user_write(sockaddr_addr, sockaddr, buffer_len))
        return _EFAULT;
    return 0;
}

static int sock_listen_bind(struct fd *sock, void *sockaddr, uint_t sockaddr_len);

static int_t sock_bind(struct fd *sock, addr_t sockaddr_addr, uint_t sockaddr_len) {
    struct sockaddr_max_ sockaddr;
    int err = sockaddr_read_bind(sockaddr_addr, &sockaddr, &sockaddr_len, sock);
    if (err < 0)
        return err;

    // INET and INET6 binds while net.listen is off (fs/net_policy.h).
    err = sock_listen_bind(sock, &sockaddr, sockaddr_len);
    if (err != 1)
        return err;

    err = bind(sock->real_fd, (void *) &sockaddr, sockaddr_len);
    if (err < 0) {
        int bind_errno = errno;
        inode_release_if_exist(sock->socket.unix_name_inode);
        sock->socket.unix_name_inode = NULL;
        if (sock->socket.unix_name_abstract != NULL) {
            unix_abstract_release(sock->socket.unix_name_abstract);
            sock->socket.unix_name_abstract = NULL;
        }
        unix_bound_remove(sock);
        sock->socket.unix_name_len = 0;
        errno = bind_errno;
        return errno_map();
    }
    sock_note_exposed(sock, &sockaddr, sockaddr_len, 1);
    return 0;
}

int_t sys_bind(fd_t sock_fd, addr_t sockaddr_addr, uint_t sockaddr_len) {
    STRACE("bind(%d, 0x%x, %d)", sock_fd, sockaddr_addr, sockaddr_len);
    struct fd *sock FD_REF = sock_getfd(sock_fd);
    if (sock == NULL)
        return sock_missing(sock_fd);
    if (fd_is_netlink_stub(sock))
        return netlink_bind(sock, sockaddr_addr, sockaddr_len);
    if (sock->socket.domain != AF_LOCAL_)
        return sock_bind(sock, sockaddr_addr, sockaddr_len);
    if (!unix_bind_begin(sock))
        return _EINVAL;
    int_t err = sock_bind(sock, sockaddr_addr, sockaddr_len);
    unix_bind_end(sock);
    return err;
}

static void fill_cred(struct ucred_ *cred) {
    cred->pid = current->tgid;
    cred->uid = current->euid;
    cred->gid = current->egid;
}

// --- Device services (fs/net_policy.h) ---

static atomic_bool device_services_allowed;

void sock_set_device_services_allowed(bool allowed) {
    atomic_store(&device_services_allowed, allowed);
}

bool sock_device_services_allowed(void) {
    return atomic_load(&device_services_allowed);
}

// A host-format INET or INET6 destination as the classifier takes it.
static bool sock_policy_dest(const void *sockaddr, size_t len, struct net_policy_addr *dest, uint16_t *port) {
    const struct sockaddr *sa = sockaddr;
    *dest = (struct net_policy_addr) {.family = sa->sa_family};
    if (sa->sa_family == AF_INET && len >= sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *in = sockaddr;
        memcpy(dest->bytes, &in->sin_addr, 4);
        *port = ntohs(in->sin_port);
        return true;
    }
    if (sa->sa_family == AF_INET6 && len >= sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *in6 = sockaddr;
        memcpy(dest->bytes, &in6->sin6_addr, 16);
        *port = ntohs(in6->sin6_port);
        return true;
    }
    return false;
}

// Whether a host-format destination is one the quick look cannot clear.
static bool sock_policy_candidate(const void *sockaddr, size_t len) {
    struct net_policy_addr dest;
    uint16_t port;
    return sockaddr != NULL && sock_policy_dest(sockaddr, len, &dest, &port) &&
        net_policy_candidate(dest, port);
}

// Whether the policy refuses a host-format destination. The phone's interface
// addresses are read only for a destination the quick look cannot clear, all
// of them however many there are; if they cannot be read, it refuses.
static bool sock_policy_refuses(const void *sockaddr, size_t len) {
    if (sockaddr == NULL || atomic_load(&device_services_allowed))
        return false;
    struct net_policy_addr dest;
    uint16_t port;
    if (!sock_policy_dest(sockaddr, len, &dest, &port) || !net_policy_candidate(dest, port))
        return false;
    struct ifaddrs *list = NULL;
    bool refused = true;
    if (getifaddrs(&list) == 0) {
        size_t count = 0;
        for (struct ifaddrs *i = list; i != NULL; i = i->ifa_next)
            count++;
        struct net_policy_addr *locals = calloc(count ? count : 1, sizeof(*locals));
        if (locals != NULL) {
            size_t n = 0;
            for (struct ifaddrs *i = list; i != NULL; i = i->ifa_next) {
                if (i->ifa_addr == NULL)
                    continue;
                if (i->ifa_addr->sa_family == AF_INET) {
                    locals[n].family = AF_INET;
                    memcpy(locals[n++].bytes, &((struct sockaddr_in *) i->ifa_addr)->sin_addr, 4);
                } else if (i->ifa_addr->sa_family == AF_INET6) {
                    locals[n].family = AF_INET6;
                    memcpy(locals[n++].bytes, &((struct sockaddr_in6 *) i->ifa_addr)->sin6_addr, 16);
                }
            }
            refused = net_policy_refuses(dest, port, locals, n);
            free(locals);
        }
        freeifaddrs(list);
    }
    if (refused)
        printk("NETPOLICY refused pid=%d comm=%.16s port=%u (device services)\n", current->pid, current->comm, port);
    return refused;
}

// A send without an address on a socket connected to a destination the
// policy might refuse: the peer is checked again, since the loopback VPN may
// have come up since the connect.
static bool sock_policy_refuses_peer(struct fd *sock) {
    if (!sock->socket.policy_recheck || atomic_load(&device_services_allowed))
        return false;
    struct sockaddr_storage peer;
    socklen_t len = sizeof(peer);
    if (getpeername(sock->real_fd, (struct sockaddr *) &peer, &len) < 0)
        return false;
    return sock_policy_refuses(&peer, len);
}

// --- Listening on the network (fs/net_policy.h, net.listen) ---

// 0 until first read or set, then 1 allowed, 2 not allowed.
static atomic_int net_listen_state;

void (*sock_listen_refused_hook)(const char *what);

static bool net_listen_default(void) {
#if defined(__APPLE__) && TARGET_OS_IPHONE
    // The app: off until its policy says otherwise (app/GuestPolicy.m).
    return false;
#else
    // The command-line runtime has no permission policy and listens as
    // before; ISH_NET_LISTEN=0 gives it the app's default, for the tests.
    const char *value = getenv("ISH_NET_LISTEN");
    return value == NULL || strcmp(value, "0") != 0;
#endif
}

static void sock_revoke_exposed(void);
// Guards the list of sockets reachable from the network and the switch.
static lock_t exposed_lock = LOCK_INITIALIZER;

// Switching the permission off also cuts off the sockets that it let reach
// the network while it was on (sock_revoke_exposed).
void sock_set_net_listen_allowed(bool allowed) {
    // Under exposed_lock: a socket noted before the change is on the list
    // for the pass below, one noted after it sees the change
    // (sock_note_exposed).
    lock(&exposed_lock);
    int old = atomic_exchange(&net_listen_state, allowed ? 1 : 2);
    unlock(&exposed_lock);
    if (!allowed && old != 2)
        sock_revoke_exposed();
}

bool sock_net_listen_allowed(void) {
    int state = atomic_load(&net_listen_state);
    if (state == 0) {
        atomic_compare_exchange_strong(&net_listen_state, &state, net_listen_default() ? 1 : 2);
        state = atomic_load(&net_listen_state);
    }
    return state == 1;
}

// TCP and UDP over IPv4 or IPv6, which the rule covers. ICMP datagram
// sockets do not listen; Unix sockets stay on the phone.
static bool sock_listen_covered(struct fd *sock, bool *udp) {
    if (sock->socket.domain != AF_INET_ && sock->socket.domain != AF_INET6_)
        return false;
    *udp = sock->socket.type != SOCK_STREAM_;
    if (!*udp)
        return true;
    return (sock->socket.type == SOCK_DGRAM_ && sock->socket.protocol == 0) ||
        ((sock->socket.type == SOCK_DGRAM_ || sock->socket.type == SOCK_RAW_) &&
         sock->socket.protocol == IPPROTO_UDP);
}

static void sock_format_addr(const void *sockaddr, char *text, size_t size) {
    const struct sockaddr *sa = sockaddr;
    char host[INET6_ADDRSTRLEN] = "?";
    if (sa->sa_family == AF_INET) {
        const struct sockaddr_in *in = sockaddr;
        inet_ntop(AF_INET, &in->sin_addr, host, sizeof(host));
        snprintf(text, size, "%s:%u", host, ntohs(in->sin_port));
    } else {
        const struct sockaddr_in6 *in6 = sockaddr;
        inet_ntop(AF_INET6, &in6->sin6_addr, host, sizeof(host));
        snprintf(text, size, "[%s]:%u", host, ntohs(in6->sin6_port));
    }
}

// One refusal: the kernel log and, in the app, the activity list.
static void sock_listen_refused(const char *what) {
    printk("NETPOLICY refused pid=%d comm=%.16s %s (net.listen)\n", current->pid, current->comm, what);
    void (*hook)(const char *) = sock_listen_refused_hook;
    if (hook != NULL)
        hook(what);
}

static bool sock_v6only(int real_fd) {
    int value = 0;
    socklen_t len = sizeof(value);
    return getsockopt(real_fd, IPPROTO_IPV6, IPV6_V6ONLY, &value, &len) == 0 && value != 0;
}

// Binds the socket to the loopback address that stands for the unspecified
// address asked (same family and port), falling back to ::1 where the host
// refuses an IPv4-mapped bind. Returns 0 or a guest error.
static int sock_bind_loopback(struct fd *sock, void *sockaddr, uint_t len, struct net_policy_addr asked) {
    struct net_policy_addr lo = net_policy_listen_loopback(asked, sock_v6only(sock->real_fd));
    struct sockaddr *sa = sockaddr;
    if (sa->sa_family == AF_INET) {
        memcpy(&((struct sockaddr_in *) sockaddr)->sin_addr, lo.bytes, 4);
    } else {
        struct sockaddr_in6 *in6 = sockaddr;
        memcpy(&in6->sin6_addr, lo.bytes, 16);
        in6->sin6_scope_id = 0;
    }
    if (bind(sock->real_fd, sockaddr, len) == 0)
        return 0;
    int saved = errno;
    if (sa->sa_family == AF_INET6 && IN6_IS_ADDR_V4MAPPED(&((struct sockaddr_in6 *) sockaddr)->sin6_addr) &&
            net_policy_unspecified(&asked) && saved != EADDRINUSE && saved != EACCES) {
        ((struct sockaddr_in6 *) sockaddr)->sin6_addr = in6addr_loopback;
        if (bind(sock->real_fd, sockaddr, len) == 0)
            return 0;
        saved = errno;
    }
    errno = saved;
    return errno_map();
}

// The policy for an INET or INET6 bind, with sockaddr in host format: 1 to
// bind as asked, 0 when it bound the socket to loopback instead, or a guest
// error (EACCES for a refused address).
static int sock_listen_bind(struct fd *sock, void *sockaddr, uint_t sockaddr_len) {
    bool udp;
    if (!sock_listen_covered(sock, &udp) || sock_net_listen_allowed())
        return 1;
    struct net_policy_addr asked;
    uint16_t port;
    if (!sock_policy_dest(sockaddr, sockaddr_len, &asked, &port))
        return 1; // the host refuses it as it is
    char what[INET6_ADDRSTRLEN + 16];
    switch (net_policy_listen(asked, port, udp)) {
        case NET_LISTEN_KEEP:
            return 1;
        case NET_LISTEN_REFUSE: {
            char text[INET6_ADDRSTRLEN + 8];
            sock_format_addr(sockaddr, text, sizeof(text));
            snprintf(what, sizeof(what), "bind %s", text);
            sock_listen_refused(what);
            return _EACCES;
        }
        case NET_LISTEN_LOOPBACK:
            break;
    }
    struct net_policy_addr normal = net_policy_normalize(asked);
    int kind = asked.family == AF_INET6 && normal.family == AF_INET ? 2 : 1;
    int err = sock_bind_loopback(sock, sockaddr, sockaddr_len, asked);
    if (err < 0)
        return err;
    sock->socket.listen_narrowed = kind;
    sock_format_addr(sockaddr, what, sizeof(what));
    printk("NETPOLICY narrowed pid=%d comm=%.16s bind to %s (net.listen)\n", current->pid, current->comm, what);
    return 0;
}

// listen() on a TCP socket that was never bound: the host would bind it to
// the wildcard address and a free port, so it is bound to loopback first.
static int sock_listen_unbound(struct fd *sock) {
    bool udp;
    if (!sock_listen_covered(sock, &udp) || udp || sock_net_listen_allowed())
        return 0;
    struct sockaddr_storage name;
    socklen_t len = sizeof(name);
    if (getsockname(sock->real_fd, (struct sockaddr *) &name, &len) < 0)
        return 0; // listen reports the problem
    struct net_policy_addr at;
    uint16_t at_port;
    if (sock_policy_dest(&name, len, &at, &at_port) && at_port != 0) {
        // Bound with a port: to the wildcard address only when a connect
        // failed after sock_listen_restore, or the bind came while net.listen
        // was on, which is also how a network address gets here. Listening
        // on either would reach the network; loopback stays allowed.
        at = net_policy_normalize(at);
        if (net_policy_listen(at, at_port, false) == NET_LISTEN_KEEP)
            return 0;
        char text[INET6_ADDRSTRLEN + 8], what[INET6_ADDRSTRLEN + 16];
        sock_format_addr(&name, text, sizeof(text));
        snprintf(what, sizeof(what), "listen on %s", text);
        sock_listen_refused(what);
        return _EACCES;
    }
    struct net_policy_addr asked = {.family = name.ss_family};
    if (name.ss_family == AF_INET) {
        if (((struct sockaddr_in *) &name)->sin_port != 0)
            return 0;
        len = sizeof(struct sockaddr_in);
    } else if (name.ss_family == AF_INET6) {
        if (((struct sockaddr_in6 *) &name)->sin6_port != 0)
            return 0;
        len = sizeof(struct sockaddr_in6);
    } else {
        return 0;
    }
    memset(&name, 0, sizeof(name));
    name.ss_family = asked.family;
#ifdef __APPLE__
    name.ss_len = (uint8_t) len;
#endif
    int err = sock_bind_loopback(sock, &name, len, asked);
    if (err < 0)
        return err;
    sock->socket.listen_narrowed = 1;
    char what[INET6_ADDRSTRLEN + 16];
    sock_format_addr(&name, what, sizeof(what));
    printk("NETPOLICY narrowed pid=%d comm=%.16s listen without bind to %s (net.listen)\n",
           current->pid, current->comm, what);
    return 0;
}

// Options a program may have set on a TCP socket before connecting, carried
// over to the socket that replaces it (sock_renew_host). Buffer sizes are left
// alone on Linux, which reports twice the size set.
static const struct {
    int level, option;
} sock_carried_options[] = {
    {SOL_SOCKET, SO_REUSEADDR}, {SOL_SOCKET, SO_REUSEPORT}, {SOL_SOCKET, SO_KEEPALIVE},
    {SOL_SOCKET, SO_LINGER}, {SOL_SOCKET, SO_RCVTIMEO}, {SOL_SOCKET, SO_SNDTIMEO},
    {SOL_SOCKET, SO_OOBINLINE},
#ifdef __APPLE__
    {SOL_SOCKET, SO_SNDBUF}, {SOL_SOCKET, SO_RCVBUF}, {SOL_SOCKET, SO_NOSIGPIPE},
    {IPPROTO_IP, IP_BOUND_IF}, {IPPROTO_IPV6, IPV6_BOUND_IF}, {IPPROTO_TCP, TCP_KEEPALIVE},
#else
    {SOL_SOCKET, SO_BINDTODEVICE}, {IPPROTO_TCP, TCP_KEEPIDLE},
#endif
    {IPPROTO_TCP, TCP_NODELAY}, {IPPROTO_TCP, TCP_KEEPINTVL}, {IPPROTO_TCP, TCP_KEEPCNT},
    {IPPROTO_IP, IP_TOS}, {IPPROTO_IP, IP_TTL},
    {IPPROTO_IPV6, IPV6_V6ONLY}, {IPPROTO_IPV6, IPV6_TCLASS}, {IPPROTO_IPV6, IPV6_UNICAST_HOPS},
};

bool sock_urgent(struct fd *sock) {
#ifdef __APPLE__
    if (sock->socket.type != SOCK_STREAM_ || sock->socket.domain == AF_LOCAL_)
        return false;
    char byte;
    if (recv(sock->real_fd, &byte, 1, MSG_OOB | MSG_PEEK | MSG_DONTWAIT) == 1)
        return true;
    // Kept among the rest of the data, it can only be found when it is next.
    int in_line = 0, at_mark = 0, waiting = 0;
    socklen_t len = sizeof(in_line);
    return getsockopt(sock->real_fd, SOL_SOCKET, SO_OOBINLINE, &in_line, &len) == 0 && in_line &&
        ioctl(sock->real_fd, SIOCATMARK, &at_mark) == 0 && at_mark &&
        ioctl(sock->real_fd, FIONREAD, &waiting) == 0 && waiting > 0;
#else
    (void) sock;
    return false;
#endif
}

static bool sock_listening(struct fd *sock) {
#ifdef __APPLE__
    // Darwin has the option's name, but its getsockopt refuses it.
    return sockrestart_is_listening(sock);
#else
    int value = 0;
    socklen_t len = sizeof(value);
    return getsockopt(sock->real_fd, SOL_SOCKET, SO_ACCEPTCONN, &value, &len) == 0 && value != 0;
#endif
}

// Puts a new TCP socket in the place of the host socket, with the options set
// so far. It is bound to nothing.
static int sock_renew_host(struct fd *sock, int family) {
    int fresh = socket(family, SOCK_STREAM, 0);
    if (fresh < 0)
        return errno_map();
    for (size_t i = 0; i < sizeof(sock_carried_options) / sizeof(sock_carried_options[0]); i++) {
        int level = sock_carried_options[i].level, option = sock_carried_options[i].option;
        if ((level == IPPROTO_IP && family != AF_INET) || (level == IPPROTO_IPV6 && family != AF_INET6))
            continue;
        char value[64], fresh_value[64];
        socklen_t value_len = sizeof(value), fresh_len = sizeof(fresh_value);
        if (getsockopt(sock->real_fd, level, option, value, &value_len) < 0)
            continue;
        if (getsockopt(fresh, level, option, fresh_value, &fresh_len) == 0 && fresh_len == value_len &&
                memcmp(value, fresh_value, value_len) == 0)
            continue;
        setsockopt(fresh, level, option, value, value_len);
    }
    int status_flags = fcntl(sock->real_fd, F_GETFL);
    int fd_flags = fcntl(sock->real_fd, F_GETFD);
    // The host descriptor keeps its number; the host drops poll and epoll
    // registrations with the old open file, so they are made again.
    if (dup2(fresh, sock->real_fd) < 0) {
        int saved = errno;
        close(fresh);
        errno = saved;
        return errno_map();
    }
    close(fresh);
    if (status_flags >= 0)
        fcntl(sock->real_fd, F_SETFL, status_flags);
    if (fd_flags >= 0)
        fcntl(sock->real_fd, F_SETFD, fd_flags);
    poll_real_reattach(sock);
    return 0;
}

// A TCP socket whose wildcard bind was narrowed to loopback and that now
// connects to another host: an outgoing connection, which net.listen leaves
// alone. A socket bound to loopback cannot reach other hosts, so a new host
// socket takes its place, with the options set so far, bound to the address
// first asked for and the same port.
static int sock_listen_restore(struct fd *sock) {
    struct sockaddr_storage name;
    socklen_t len = sizeof(name);
    if (getsockname(sock->real_fd, (struct sockaddr *) &name, &len) < 0)
        return errno_map();
    int err = sock_renew_host(sock, name.ss_family);
    if (err < 0)
        return err;
    if (name.ss_family == AF_INET) {
        ((struct sockaddr_in *) &name)->sin_addr.s_addr = htonl(INADDR_ANY);
    } else {
        struct in6_addr *a = &((struct sockaddr_in6 *) &name)->sin6_addr;
        *a = in6addr_any;
        if (sock->socket.listen_narrowed == 2)
            a->s6_addr[10] = a->s6_addr[11] = 0xff;
    }
    sock->socket.listen_narrowed = 0;
    if (bind(sock->real_fd, (struct sockaddr *) &name, len) < 0) {
        // The port was taken meanwhile: any free port, as an unbound socket
        // would get at connect.
        if (name.ss_family == AF_INET)
            ((struct sockaddr_in *) &name)->sin_port = 0;
        else
            ((struct sockaddr_in6 *) &name)->sin6_port = 0;
        if (bind(sock->real_fd, (struct sockaddr *) &name, len) < 0)
            return errno_map();
    }
    return 0;
}

// Whether a host-format destination is loopback, in any form.
static bool sock_dest_loopback(const void *sockaddr, size_t len) {
    struct net_policy_addr dest;
    uint16_t port;
    if (!sock_policy_dest(sockaddr, len, &dest, &port))
        return true;
    dest = net_policy_normalize(dest);
    return net_policy_loopback(&dest) || net_policy_unspecified(&dest);
}

// connect() to an address without a family ends the association.
static int sock_disconnect(struct fd *sock) {
#if defined(__APPLE__)
    if (disconnectx(sock->real_fd, SAE_ASSOCID_ANY, SAE_CONNID_ANY) < 0 && errno != ENOTCONN && errno != EINVAL)
        return errno_map();
#else
    struct sockaddr none = {.sa_family = AF_UNSPEC};
    if (connect(sock->real_fd, &none, sizeof(none)) < 0)
        return errno_map();
#endif
    return 0;
}

#ifdef __APPLE__
// connect called again for a connection that was under way. Linux waits for
// it, or answers 0 if it has been made since, which is also how a call
// restarted after a signal goes on. Darwin answers EALREADY or EISCONN.
static int sock_connect_again(struct fd *sock, int error) {
    if (error == EALREADY) {
        int flags = fcntl(sock->real_fd, F_GETFL);
        if (flags >= 0 && flags & O_NONBLOCK)
            return _EALREADY;
        int err = sock_wait_for(sock, POLLOUT, SO_SNDTIMEO);
        if (err < 0)
            return err == _EAGAIN ? _EINPROGRESS : err;
        int failed = 0;
        socklen_t len = sizeof(failed);
        if (getsockopt(sock->real_fd, SOL_SOCKET, SO_ERROR, &failed, &len) < 0)
            return errno_map();
        if (failed != 0) {
            sock->socket.connecting = false;
            sock->socket.connect_failed = true;
            errno = failed;
            return errno_map();
        }
    }
    sock->socket.connecting = false;
    return 0;
}
#endif

#ifdef __APPLE__
// Whether a socket of ours listens at this host name.
static bool unix_name_listens(const struct sockaddr_un *name) {
    bool listens = false;
    lock(&unix_bound_lock);
    struct fd *sock;
    list_for_each_entry(&unix_bound, sock, socket.unix_bound_link) {
        struct sockaddr_un bound;
        if (unix_host_path(bound.sun_path, sizeof(bound.sun_path), sock->socket.unix_id) >= 0 &&
                strcmp(bound.sun_path, name->sun_path) == 0) {
            listens = sock_listening(sock);
            break;
        }
    }
    unlock(&unix_bound_lock);
    return listens;
}

// Darwin refuses a Unix connection when the listener's queue is full. On Linux
// the call waits for room, or says EAGAIN. There is nothing to wait on, so it
// is tried again from time to time.
static int unix_connect_host(struct fd *sock, struct sockaddr_un *name, socklen_t len) {
    long timeout_ms = -1, start_ms = 0;
    for (useconds_t pause = 1000;; pause = pause < 16000 ? pause * 2 : pause) {
        int err = connect(sock->real_fd, (struct sockaddr *) name, len);
        if (err == 0 || errno != ECONNREFUSED || sock->socket.type == SOCK_DGRAM_)
            return err;
        if (!unix_name_listens(name)) {
            errno = ECONNREFUSED;
            return -1;
        }
        if (timeout_ms < 0) {
            timeout_ms = sock_get_timeout_ms(sock->real_fd, SO_SNDTIMEO);
            start_ms = monotonic_ms();
        }
        int flags = fcntl(sock->real_fd, F_GETFL);
        errno = 0;
        if ((flags >= 0 && flags & O_NONBLOCK) || (timeout_ms > 0 && monotonic_ms() - start_ms >= timeout_ms))
            errno = EAGAIN;
        else if (sock_wait_over())
            errno = EINTR;
        if (errno != 0)
            return -1;
        usleep(pause);
    }
}
#endif

// The host's connect for a TCP socket, which may wait for long. A signal ends
// the wait, but the connection goes on being made, so it must have begun.
#ifdef __APPLE__
// Darwin answers EISCONN to a connect on a socket that is connected, on one
// that still connects, and on one whose attempt failed, and it has no more use
// for the last. Returns 0 if there is a connection, EALREADY if it is still
// being made, or the error that ended the attempt.
static int sock_connect_state(struct fd *sock) {
    struct sockaddr_storage peer;
    socklen_t len = sizeof(peer);
    if (getpeername(sock->real_fd, (struct sockaddr *) &peer, &len) == 0)
        return 0;
    struct pollfd over = {.fd = sock->real_fd, .events = POLLOUT};
    if (poll(&over, 1, 0) == 0)
        return EALREADY;
    // Made between the two looks.
    len = sizeof(peer);
    if (getpeername(sock->real_fd, (struct sockaddr *) &peer, &len) == 0)
        return 0;
    int failed = 0;
    len = sizeof(failed);
    getsockopt(sock->real_fd, SOL_SOCKET, SO_ERROR, &failed, &len);
    return failed != 0 ? failed : ECONNABORTED;
}
#endif

static int sock_connect_host(struct fd *sock, void *sockaddr, socklen_t len) {
    int flags = fcntl(sock->real_fd, F_GETFL), err;
    if (flags < 0 || flags & O_NONBLOCK)
        return connect(sock->real_fd, sockaddr, len);
#ifdef __APPLE__
    // A connect called again does not wait for the attempt that a signal
    // interrupted, so the attempt is started and then waited for.
    fcntl(sock->real_fd, F_SETFL, flags | O_NONBLOCK);
    err = connect(sock->real_fd, sockaddr, len);
    int error = errno;
    fcntl(sock->real_fd, F_SETFL, flags);
    errno = error;
    if (err == 0 || error != EINPROGRESS)
        return err;
    sock->socket.connecting = true;
    do {
        error = sock_host_wait(sock, true, false, SO_SNDTIMEO);
        if (error == 0)
            error = sock_connect_state(sock);
        else if (error == EAGAIN)
            error = EINPROGRESS;
    } while (error == EALREADY || (error == EINTR && !sock_wait_over()));
    errno = error;
    return error == 0 ? 0 : -1;
#else
    for (;;) {
        HOST_WAIT(err, sock_wait_over(), connect(sock->real_fd, sockaddr, len));
        if (err == 0 || errno != EINTR)
            return err;
        fcntl(sock->real_fd, F_SETFL, flags | O_NONBLOCK);
        err = connect(sock->real_fd, sockaddr, len);
        int error = errno;
        fcntl(sock->real_fd, F_SETFL, flags);
        errno = error;
        if (err == 0 || error == EISCONN)
            return 0;
        if (error != EINPROGRESS && error != EALREADY)
            return err;
        if (sock_wait_over()) {
            errno = EINTR;
            return -1;
        }
    }
#endif
}

int_t sys_connect(fd_t sock_fd, addr_t sockaddr_addr, uint_t sockaddr_len) {
    STRACE("connect(%d, 0x%x, %d)", sock_fd, sockaddr_addr, sockaddr_len);
    struct fd *sock FD_REF = sock_getfd(sock_fd);
    if (sock == NULL)
        return sock_missing(sock_fd);
    struct sockaddr_max_ sockaddr;
    uint16_t family;
    if (sockaddr_len < sizeof(family) || sockaddr_len > sizeof(sockaddr))
        return _EINVAL;
    if (user_get(sockaddr_addr, family))
        return _EFAULT;
    if (family == 0 && (sock->socket.domain != AF_LOCAL_ || sock->socket.type == SOCK_DGRAM_))
        return sock_disconnect(sock);
    // (An IPv6 datagram socket also goes to an IPv4 address.)
    if (family != sock->socket.domain &&
            !(sock->socket.domain == AF_INET6_ && family == AF_INET_ && sock->socket.type == SOCK_DGRAM_))
        return sock->socket.domain == AF_LOCAL_ ? _EINVAL : _EAFNOSUPPORT;
    int err = sockaddr_read(sockaddr_addr, &sockaddr, &sockaddr_len);
    if (err < 0)
        return err;
    if (unix_type_differs(sock, &sockaddr, sockaddr_len))
        return _EPROTOTYPE;
    // A Unix socket that lost its peer stays connected on Linux. Darwin would
    // connect it again, and it would be on the list of pending ones twice.
    if (sock->socket.domain == AF_LOCAL_ && sock->socket.unix_connected)
        return _EISCONN;
    // As a firewall rule that rejects: the connection is refused at once.
    if (sock_policy_refuses(&sockaddr, sockaddr_len))
        return _ECONNREFUSED;
    sock->socket.policy_recheck = sock_policy_candidate(&sockaddr, sockaddr_len);
    // A wildcard bind narrowed to loopback, then an outgoing connection.
    if (sock->socket.listen_narrowed && sock->socket.type == SOCK_STREAM_ &&
            !sock_dest_loopback(&sockaddr, sockaddr_len)) {
        // A listener does not connect: Linux answers EISCONN (Darwin
        // EOPNOTSUPP), and the listener and its queue stay.
        if (sock_listening(sock))
            return _EISCONN;
        err = sock_listen_restore(sock);
        if (err < 0)
            return err;
    }

    // A listener shut down before (sys_shutdown) is a socket that connects
    // now: poll reports the connection's own state from here on.
    sock->socket.listen_shut = 0;
    if (sock_is_tcp(sock))
        err = sock_connect_host(sock, &sockaddr, sockaddr_len);
#ifdef __APPLE__
    else if (sock->socket.domain == AF_LOCAL_)
        err = unix_connect_host(sock, (struct sockaddr_un *) &sockaddr, sockaddr_len);
#endif
    else
        err = connect(sock->real_fd, (void *) &sockaddr, sockaddr_len);
#ifdef __APPLE__
    // Darwin has no more use for a TCP socket after a connection that failed.
    // On Linux it is ready for the next attempt, once the program has been
    // told of the failure.
    if (err < 0 && (errno == EINVAL || errno == EISCONN) && sock_is_tcp(sock) &&
            (sock->socket.connecting || sock->socket.connect_failed)) {
        int refused = errno;
        if (sock->socket.connecting) {
            int failed = sock_connect_state(sock);
            if (failed == EALREADY) {
                refused = EALREADY;
            } else if (failed != 0) {
                sock->socket.connecting = false;
                sock->socket.connect_failed = true;
                errno = failed;
                return errno_map();
            }
            errno = refused;
        } else {
            err = sock_renew_host(sock, ((struct sockaddr *) &sockaddr)->sa_family);
            if (err < 0)
                return err;
            sock->socket.connect_failed = false;
            err = sock_connect_host(sock, &sockaddr, sockaddr_len);
        }
    }
#endif
    if (err < 0) {
        int ce = errno;
#ifdef __APPLE__
        if (sock->socket.connecting && (ce == EALREADY || ce == EISCONN))
            return sock_connect_again(sock, ce);
        sock->socket.connecting = ce == EINTR || ce == EINPROGRESS;
        sock->socket.connection_seen = false;
        sock->socket.connect_failed = !sock->socket.connecting && ce != EISCONN && ce != EALREADY;
#endif
        // Log connect failures except the routine nonblock in-progress case,
        // so VPN / routing issues are visible in user-shared logs.
        if (ce != EINPROGRESS && ce != EALREADY && ce != EINTR) {
            printk("NETDIAG connect(pid=%d comm=%.16s fd=%d) errno=%d\n",
                   current->pid, current->comm, sock_fd, ce);
        }
        // That the connection is made is told like room to write.
        if (ce == EINPROGRESS)
            sock->async_full = true;
        // The name is there but no socket of ours is behind it.
        if (ce == ENOENT && sock->socket.domain == AF_LOCAL_)
            ce = ECONNREFUSED;
        errno = ce;
        return errno_map();
    }

#ifdef __APPLE__
    sock->socket.connecting = sock->socket.connect_failed = false;
#endif

    // Only connection-oriented sockets have an accept() to pair with;
    // a datagram socket must not see a token ahead of its first datagram.
    if (sock->socket.domain == AF_LOCAL_ &&
            (sock->socket.type == SOCK_STREAM_ || sock->socket.type == SOCK_SEQPACKET_)) {
        fill_cred(&sock->socket.unix_cred);
        sock->socket.unix_connected = true;
        assert(sock->socket.unix_peer == NULL);
        // Send our token to the other end so accept() can set up the peer
        // pointers; do not wait for it.
        lock(&peer_lock);
        // It cannot be guessed: another thread writing on this socket before
        // us could otherwise claim someone else's connection, and with it
        // their ids for SO_PEERCRED. Without one there is no pair.
        uint64_t token = 0;
        bool known = get_random((char *) &token, sizeof(token)) == 0 && token != 0;
        ssize_t res = write(sock->real_fd, &token, sizeof(token));
        if (known && res == sizeof(token)) {
            sock->socket.unix_connect_token = token;
            list_add_tail(&unix_pending_connects, &sock->socket.unix_pending);
        }
        unlock(&peer_lock);
    }

    return err;
}

int_t sys_listen(fd_t sock_fd, int_t backlog) {
    STRACE("listen(%d, %d)", sock_fd, backlog);
    struct fd *sock FD_REF = sock_getfd(sock_fd);
    if (sock == NULL)
        return sock_missing(sock_fd);
    int err = sock_listen_unbound(sock);
    if (err < 0)
        return err;
    err = listen(sock->real_fd, backlog);
    if (err < 0)
        return errno_map();
    sockrestart_begin_listen(sock);
    sock->socket.listen_shut = 0;
    struct sockaddr_storage name;
    socklen_t name_len = sizeof(name);
    if (getsockname(sock->real_fd, (struct sockaddr *) &name, &name_len) == 0)
        sock_note_exposed(sock, &name, name_len, 1);
    return err;
}

int_t sys_accept(fd_t sock_fd, addr_t sockaddr_addr, addr_t sockaddr_len_addr) {
    STRACE("accept(%d, 0x%x, 0x%x)", sock_fd, sockaddr_addr, sockaddr_len_addr);
    struct fd *sock FD_REF = sock_getfd(sock_fd);
    if (sock == NULL)
        return sock_missing(sock_fd);
    if (sock->socket.type != SOCK_STREAM_ && sock->socket.type != SOCK_SEQPACKET_)
        return _EOPNOTSUPP;
    dword_t sockaddr_len = 0;
    dword_t sockaddr_buffer_len = 0;
    if (sockaddr_addr != 0) {
        if (sockaddr_len_addr == 0 || user_get(sockaddr_len_addr, sockaddr_buffer_len))
            return _EFAULT;
        if ((int_t) sockaddr_buffer_len < 0)
            return _EINVAL;
        sockaddr_len = sizeof(struct sockaddr_max_);
    }

    struct sockaddr_max_ sockaddr;
    int client;
    do {
        sockrestart_begin_listen_wait(sock);
        client = -1;
        errno = sock_host_waits(sock) ? sock_host_wait(sock, false, true, SO_RCVTIMEO) : 0;
        if (errno == 0)
            client = accept(sock->real_fd,
                    sockaddr_addr != 0 ? (void *) &sockaddr : NULL,
                    sockaddr_addr != 0 ? &sockaddr_len : NULL);
        sockrestart_end_listen_wait(sock);
    } while (sockrestart_should_restart_listen_wait() && errno == EINTR);
    if (client < 0) {
        // shutdown() took the listener away under this wait (sys_shutdown).
        // Darwin may end the wait with an error of its own; Linux reports
        // EINVAL.
        int saved = errno;
        if (saved != EINTR && saved != EAGAIN && saved != EWOULDBLOCK && !sock_listening(sock))
            return _EINVAL;
        errno = saved;
        return errno_map();
    }

    if (sockaddr_addr != 0) {
        // Darwin gives no address at all for a peer without a name.
        if (sockaddr_len == 0 && sock->socket.domain == AF_LOCAL_) {
            ((struct sockaddr *) &sockaddr)->sa_family = AF_LOCAL;
            sockaddr_len = offsetof(struct sockaddr_un, sun_path);
        }
#ifdef __APPLE__
        // Nor for a client that is gone again. Linux still has its address;
        // without any, a server took the answer for a fault of the listener.
        if (sockaddr_len == 0 && (sock->socket.domain == AF_INET_ || sock->socket.domain == AF_INET6_)) {
            bool six = sock->socket.domain == AF_INET6_;
            memset(&sockaddr, 0, sizeof(sockaddr));
            ((struct sockaddr *) &sockaddr)->sa_family = six ? AF_INET6 : AF_INET;
            sockaddr_len = six ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in);
        }
#endif
        int err = sockaddr_write(sockaddr_addr, &sockaddr, sockaddr_buffer_len, &sockaddr_len);
        if (err < 0) {
            close(client);
            return err;
        }
        if (user_put(sockaddr_len_addr, sockaddr_len)) {
            close(client);
            return _EFAULT;
        }
    }

#ifdef __APPLE__
    // On Linux an accepted socket waits, whatever its listener does.
    int client_flags = fcntl(client, F_GETFL);
    if (client_flags >= 0 && client_flags & O_NONBLOCK)
        fcntl(client, F_SETFL, client_flags & ~O_NONBLOCK);
#endif

    struct fd *client_fd = sock_fd_alloc(client,
            sock->socket.domain, sock->socket.type, sock->socket.protocol);
    if (IS_ERR(client_fd))
        return PTR_ERR(client_fd);
    // A connection that came in on a network address.
    if (sock->socket.listen_exposed) {
        struct sockaddr_storage local;
        socklen_t local_len = sizeof(local);
        if (getsockname(client, (struct sockaddr *) &local, &local_len) == 0)
            sock_note_exposed(client_fd, &local, local_len, 2);
    }
    // Pin the original accepted object before publication. A guest fd lookup
    // afterwards could name an unrelated replacement (or nothing).
    struct fd_install_token token = {};
    fd_t client_f = f_install_owned(fd_retain(client_fd), 0, &token);
    if (client_f < 0) {
        f_install_release(&token);
        fd_close(client_fd);
        return client_f;
    }

    if (client_fd->socket.domain == AF_LOCAL_) {
        fill_cred(&client_fd->socket.unix_cred);
        client_fd->socket.unix_connected = true;
        if (sock_passcred(sock)) {
            struct sock_kept *kept = sock_kept_get(client_fd, true);
            if (kept != NULL)
                atomic_store(&kept->passcred, true);
        }
        // It has the listener's name.
        client_fd->socket.unix_name_len = sock->socket.unix_name_len;
        memcpy(client_fd->socket.unix_name, sock->socket.unix_name, sock->socket.unix_name_len);
        uint64_t connect_token;
        // The client writes its token just after its host connect() returns,
        // so it may not be here yet: wait briefly for it rather than leave it
        // for the guest to read as data.
        struct pollfd token_poll = {.fd = client_fd->real_fd, .events = POLLIN};
        poll(&token_poll, 1, 1000);
        // (Without waiting: nothing would end that wait.)
        ssize_t res = recv(client_fd->real_fd, &connect_token, sizeof(connect_token), MSG_DONTWAIT);
        if (res == sizeof(connect_token)) {
            lock(&peer_lock);
            struct fd *peer;
            list_for_each_entry(&unix_pending_connects, peer, socket.unix_pending) {
                if (peer->socket.unix_connect_token != connect_token)
                    continue;
                list_remove(&peer->socket.unix_pending);
                peer->socket.unix_connect_token = 0;
                client_fd->socket.unix_peer = peer;
                peer->socket.unix_peer = client_fd;
                notify(&peer->socket.unix_got_peer);
                break;
            }
            unlock(&peer_lock);
        }
    }
    // Never release a socket or table reference while holding peer_lock.
    f_install_release(&token);
    fd_close(client_fd);
    return client_f;
}

int_t sys_accept4(fd_t sock_fd, addr_t sockaddr_addr, addr_t sockaddr_len_addr, int_t flags) {
    STRACE("accept4(%d, 0x%x, 0x%x, 0x%x)", sock_fd, sockaddr_addr, sockaddr_len_addr, flags);
    if (flags & ~(SOCK_NONBLOCK_ | SOCK_CLOEXEC_))
        return _EINVAL;
    int_t client_f = sys_accept(sock_fd, sockaddr_addr, sockaddr_len_addr);
    if (client_f < 0)
        return client_f;
    struct fd *client_fd FD_REF = f_get_retained(client_f);
    if (client_fd != NULL) {
        if (flags & SOCK_NONBLOCK_)
            fd_setflags(client_fd, O_NONBLOCK_);
        if (flags & SOCK_CLOEXEC_) {
            lock(&current->files->lock);
            bit_set(client_f, current->files->cloexec);
            unlock(&current->files->lock);
        }
    }
    return client_f;
}

static int copy_unix_name(struct sockaddr_max_ *sockaddr, dword_t buffer_len, dword_t *sockaddr_len, struct fd *sock) {
    struct sockaddr_ *fake_addr = (void *) sockaddr;
    size_t name_len_full = sock->socket.unix_name_len;
    if (name_len_full > sizeof(sockaddr->data))
        name_len_full = sizeof(sockaddr->data);
    size_t full_len = offsetof(struct sockaddr_, data) + name_len_full;
    *sockaddr_len = full_len;
    if (buffer_len > sizeof(*sockaddr))
        buffer_len = sizeof(*sockaddr);
    if (buffer_len < offsetof(struct sockaddr_, data))
        return 0;

    fake_addr->family = PF_LOCAL_;
    size_t data_len = buffer_len - offsetof(struct sockaddr_, data);
    size_t name_len = name_len_full;
    if (name_len > data_len)
        name_len = data_len;
    memset(fake_addr->data, 0, data_len);
    memcpy(fake_addr->data, sock->socket.unix_name, name_len);
    return 0;
}

int_t sys_getsockname(fd_t sock_fd, addr_t sockaddr_addr, addr_t sockaddr_len_addr) {
    STRACE("getsockname(%d, 0x%x, 0x%x)", sock_fd, sockaddr_addr, sockaddr_len_addr);
    struct fd *sock FD_REF = sock_getfd(sock_fd);
    if (sock == NULL)
        return sock_missing(sock_fd);
    if (fd_is_netlink_stub(sock)) {
        uint32_t len;
        if (user_get(sockaddr_len_addr, len)) return _EFAULT;
        int err = netlink_name(sock, sockaddr_addr, len);
        if (err < 0) return err;
        len = sizeof(struct sockaddr_nl_);
        return user_put(sockaddr_len_addr, len) ? _EFAULT : 0;
    }
    dword_t sockaddr_len;
    if (user_get(sockaddr_len_addr, sockaddr_len))
        return _EFAULT;
    dword_t sockaddr_buffer_len = sockaddr_len;
    if ((int_t) sockaddr_buffer_len < 0)
        return _EINVAL;
    sockaddr_len = sizeof(struct sockaddr_max_);
    struct sockaddr_max_ sockaddr;

    // if this is a unix socket, return the same string passed to bind
    if (sock->socket.domain == PF_LOCAL_) {
        int err = copy_unix_name(&sockaddr, sockaddr_buffer_len, &sockaddr_len, sock);
        if (err < 0)
            return err;
        size_t write_len = sockaddr_buffer_len < sockaddr_len ? sockaddr_buffer_len : sockaddr_len;
        if (write_len != 0 && user_write(sockaddr_addr, &sockaddr, write_len))
            return _EFAULT;
        if (user_put(sockaddr_len_addr, sockaddr_len))
            return _EFAULT;
        return 0;
    }

    int res = getsockname(sock->real_fd, (void *) &sockaddr, &sockaddr_len);
    if (res < 0)
        return errno_map();

    int err = sockaddr_write(sockaddr_addr, &sockaddr, sockaddr_buffer_len, &sockaddr_len);
    if (err < 0)
        return err;
    if (user_put(sockaddr_len_addr, sockaddr_len))
        return _EFAULT;
    return res;
}

// The name the other end of a Unix connection has now, which it may have got
// after they were connected. Darwin keeps the one from before, or none. False
// if there is no other end, or it is not known.
static bool unix_peer_name(struct fd *sock, struct sockaddr_max_ *sockaddr, uint_t *sockaddr_len) {
    if (sock->socket.domain != AF_LOCAL_)
        return false;
    lock(&peer_lock);
    struct fd *peer = sock->socket.unix_peer;
    if (peer != NULL)
        copy_unix_name(sockaddr, sizeof(*sockaddr), sockaddr_len, peer);
    unlock(&peer_lock);
    return peer != NULL;
}

// sockaddr_write for the sender of a message: the other end, if there is one.
static int sockaddr_write_sender(struct fd *sock, ssize_t got, addr_t sockaddr_addr, void *sockaddr, uint_t buffer_len, uint_t *sockaddr_len) {
    struct sockaddr_max_ name;
    uint_t name_len;
    // (The end of a stream has no sender.)
    if ((got == 0 && sock->socket.type == SOCK_STREAM_) || !unix_peer_name(sock, &name, &name_len))
        return sockaddr_write(sockaddr_addr, sockaddr, buffer_len, sockaddr_len);
    // One without a name is no sender with an address of two bytes.
    if (name_len == offsetof(struct sockaddr_max_, data))
        name_len = 0;
    *sockaddr_len = name_len;
    return user_write(sockaddr_addr, &name, buffer_len < name_len ? buffer_len : name_len) ? _EFAULT : 0;
}

int_t sys_getpeername(fd_t sock_fd, addr_t sockaddr_addr, addr_t sockaddr_len_addr) {
    STRACE("getpeername(%d, 0x%x, 0x%x)", sock_fd, sockaddr_addr, sockaddr_len_addr);
    struct fd *sock FD_REF = sock_getfd(sock_fd);
    if (sock == NULL)
        return sock_missing(sock_fd);
    dword_t sockaddr_len;
    if (user_get(sockaddr_len_addr, sockaddr_len))
        return _EFAULT;
    dword_t sockaddr_buffer_len = sockaddr_len;
    if ((int_t) sockaddr_buffer_len < 0)
        return _EINVAL;
    sockaddr_len = sizeof(struct sockaddr_max_);

    struct sockaddr_max_ sockaddr;
    int res = getpeername(sock->real_fd, (void *) &sockaddr, &sockaddr_len);
    if (res < 0) // Darwin says EINVAL once the connection is over
        return errno == EINVAL ? _ENOTCONN : errno_map();
    struct sockaddr_max_ name;
    if (unix_peer_name(sock, &name, &sockaddr_len)) {
        if (user_write(sockaddr_addr, &name, sockaddr_buffer_len < sockaddr_len ? sockaddr_buffer_len : sockaddr_len) ||
                user_put(sockaddr_len_addr, sockaddr_len))
            return _EFAULT;
        return 0;
    }
    if (sockaddr_len == 0 && sock->socket.domain == AF_LOCAL_) {
        ((struct sockaddr *) &sockaddr)->sa_family = AF_LOCAL;
        sockaddr_len = offsetof(struct sockaddr_un, sun_path);
    }

    int err = sockaddr_write(sockaddr_addr, &sockaddr, sockaddr_buffer_len, &sockaddr_len);
    if (err < 0)
        return err;
    if (user_put(sockaddr_len_addr, sockaddr_len))
        return _EFAULT;
    return res;
}

int_t sys_socketpair(dword_t domain, dword_t type, dword_t protocol, addr_t sockets_addr) {
    STRACE("socketpair(%d, %d, %d, 0x%x)", domain, type, protocol, sockets_addr);
    int real_domain = sock_family_to_real(domain);
    if (real_domain < 0)
        return _EAFNOSUPPORT;
    int kind_err = sock_kind_check(domain, &type, &protocol);
    if (kind_err < 0)
        return kind_err;
    if (domain != AF_LOCAL_)
        return _EOPNOTSUPP;
    int real_type = sock_type_to_real(type, protocol);
    if (real_type < 0)
        return _EINVAL;

    int sockets[2];
    int err = socketpair(real_domain, real_type, protocol, sockets);
    if (err < 0)
        return errno_map();
    unix_host_room(sockets[0]);
    unix_host_room(sockets[1]);

    // Allocate and install unlocked: failed f_install can enter sock_close,
    // which takes peer_lock. Each constructor consumes exactly one host end.
    struct fd *sock1 = sock_fd_alloc(sockets[0], domain, type, protocol);
    if (IS_ERR(sock1)) {
        close(sockets[1]); // This end has not been handed off yet.
        return PTR_ERR(sock1);
    }
    struct fd *sock2 = sock_fd_alloc(sockets[1], domain, type, protocol);
    if (IS_ERR(sock2)) {
        fd_close(sock1);
        return PTR_ERR(sock2);
    }

    // Keep the ORIGINAL objects alive across both publications and linking.
    // Looking up the numbers afterwards cannot protect against close/reuse.
    int fake_sockets[2];
    struct fd_install_token tokens[2] = {};
    err = fake_sockets[0] = f_install_owned(fd_retain(sock1), type & ~SOCKET_TYPE_MASK, &tokens[0]);
    if (err < 0)
        goto out_refs;
    err = fake_sockets[1] = f_install_owned(fd_retain(sock2), type & ~SOCKET_TYPE_MASK, &tokens[1]);
    if (err < 0)
        goto close_fake_0;
    if (domain == AF_LOCAL_) {
        fill_cred(&sock1->socket.unix_cred);
        fill_cred(&sock2->socket.unix_cred);
        sock1->socket.unix_connected = sock2->socket.unix_connected =
            sock1->socket.type != SOCK_DGRAM_;
        lock(&peer_lock);
        sock1->socket.unix_peer = sock2;
        sock2->socket.unix_peer = sock1;
        unlock(&peer_lock);
    }

    err = _EFAULT;
    if (user_put(sockets_addr, fake_sockets))
        goto close_fake_1;
    STRACE(" [%d, %d]", fake_sockets[0], fake_sockets[1]);
    err = 0;
    goto out_refs;

close_fake_1:
    f_uninstall(&tokens[1]);
close_fake_0:
    f_uninstall(&tokens[0]);
out_refs:
    f_install_release(&tokens[0]);
    f_install_release(&tokens[1]);
    fd_close(sock1);
    fd_close(sock2);
    return err;
}

// --- Sends through a bounded host buffer ---
//
// The guest's bytes pass through a host buffer, which is never larger than
// SEND_CHUNK_: a stream socket sends chunk after chunk (stopping at a short
// send, as a non-blocking one makes), a message socket sends one message of
// at most SEND_MESSAGE_MAX_ bytes (both hosts refuse datagrams far smaller
// with EMSGSIZE anyway). The guest range is checked before it is copied:
// a stream sends what precedes the first page it cannot read, a message
// is not sent at all (EFAULT), as on Linux.
#define SEND_CHUNK_ (1u << 20)
#define SEND_MESSAGE_MAX_ (256u << 10)
#define SEND_MAX_ 0x7ffff000u

struct send_vec {
    addr_t base;
    uint64_t len;
};

bool sock_is_message_socket(struct fd *fd) {
    return fd->ops == &socket_fdops && fd->socket.type != SOCK_STREAM_;
}

static size_t send_vec_total(const struct send_vec *v, unsigned n) {
    uint64_t total = 0;
    for (unsigned i = 0; i < n && total < SEND_MAX_; i++)
        total += v[i].len > SEND_MAX_ ? SEND_MAX_ : v[i].len;
    return total > SEND_MAX_ ? SEND_MAX_ : (size_t) total;
}

// Copies up to max bytes from the guest vector, from element *i offset *in
// on, into buf and moves the position on. *faulted is set when a page the
// guest cannot read stopped it.
static size_t send_gather(const struct send_vec *v, unsigned n, unsigned *i, uint64_t *in,
                          char *buf, size_t max, bool *faulted) {
    size_t done = 0;
    *faulted = false;
    while (done < max && *i < n) {
        uint64_t left = v[*i].len - *in;
        size_t len = left > max - done ? max - done : (size_t) left;
        if (len > 0) {
            addr_t at = v[*i].base + *in;
            size_t ok = user_accessible(at, len, false);
            if (ok > 0 && user_read(at, buf + done, ok))
                ok = 0;
            done += ok;
            *in += ok;
            if (ok < len) {
                *faulted = true;
                break;
            }
        }
        if (*in == v[*i].len) {
            (*i)++;
            *in = 0;
        }
    }
    return done;
}

static ssize_t host_sendto(struct fd *sock, const void *buf, size_t size, int real_flags, dword_t flags,
        void *name, socklen_t name_len);

int_t sys_sendto(fd_t sock_fd, addr_t buffer_addr, dword_t len, dword_t flags, addr_t sockaddr_addr, dword_t sockaddr_len) {
    struct fd *sock FD_REF = sock_getfd(sock_fd);
    if (sock == NULL)
        return sock_missing(sock_fd);
    if (sock_revoked(sock))
        return _ENETDOWN;
    if (fd_is_netlink_stub(sock)) {
        if (flags & ~(MSG_DONTWAIT_ | 0x4000)) return _EOPNOTSUPP;
        int err = netlink_destination(sockaddr_addr, sockaddr_len);
        if (err < 0) return err;
        if (len > NETLINK_BUFFER_SIZE) return _EMSGSIZE;
        char req[NETLINK_BUFFER_SIZE];
        if (len && user_read(buffer_addr, req, len)) return _EFAULT;
        return netlink_stub_reply(sock, req, len);
    }
    STRACE("sendto(%d, %#x, %d, %d, 0x%x, %d)", sock_fd, buffer_addr, len, flags, sockaddr_addr, sockaddr_len);
    int real_flags = sock_flags_to_real(flags);
    if (real_flags < 0)
        return _EINVAL;
    struct sockaddr_max_ sockaddr;
    if (sockaddr_addr && (sock_is_records(sock) ||
            (sock->socket.type == SOCK_STREAM_ && sock->socket.domain != AF_LOCAL_))) {
        // A connection has its peer: the address must be there to read and is
        // not looked at.
        if (sockaddr_len > sizeof(sockaddr))
            return _EINVAL;
        if (user_read(sockaddr_addr, &sockaddr, sockaddr_len))
            return _EFAULT;
        sockaddr_addr = 0;
    }
    if (sockaddr_addr) {
        int err = sockaddr_read(sockaddr_addr, &sockaddr, &sockaddr_len);
        if (err < 0)
            return err;
        if (sock->socket.type == SOCK_DGRAM_ && unix_type_differs(sock, &sockaddr, sockaddr_len))
            return _EPROTOTYPE;
        // A datagram a local firewall rule drops: EPERM, as on Linux.
        if (sock_policy_refuses(&sockaddr, sockaddr_len))
            return _EPERM;
    } else if (sock_policy_refuses_peer(sock)) {
        return _EPERM;
    }
    struct send_vec v = {buffer_addr, len};
    size_t total = send_vec_total(&v, 1);
    bool message = sock_is_message_socket(sock);
    if (message && total > SEND_MESSAGE_MAX_)
        return _EMSGSIZE;
    size_t chunk = total < SEND_CHUNK_ ? total : SEND_CHUNK_;
    char *buffer = malloc(chunk ? chunk : 1);
    if (buffer == NULL)
        return _ENOMEM;
    unsigned i = 0;
    uint64_t in = 0;
    size_t done = 0;
    ssize_t err = 0;
    do {
        bool faulted;
        size_t got = send_gather(&v, 1, &i, &in, buffer, chunk, &faulted);
        if (faulted && (message || got == 0)) {
            err = _EFAULT;
            break;
        }
        ssize_t res = host_sendto(sock, buffer, got, real_flags, flags,
                sockaddr_addr ? (void *) &sockaddr : NULL, sockaddr_addr ? sockaddr_len : 0);
        if (res < 0) {
            if (errno == ENOENT && sock->socket.domain == AF_LOCAL_)
                errno = ECONNREFUSED;
            err = done > 0 ? 0 : sock_send_errno(sock, flags);
            break;
        }
        done += (size_t) res;
        if ((size_t) res < got || faulted || message)
            break;
    } while (done < total);
    free(buffer);
    return done > 0 || (total == 0 && err == 0) ? (int_t) done : (int_t) err;
}

// Read a socket timeout option as milliseconds. Returns 0 if unset or error.
static long sock_get_timeout_ms(int real_fd, int optname) {
    struct timeval tv = {0, 0};
    socklen_t len = sizeof(tv);
    if (getsockopt(real_fd, SOL_SOCKET, optname, &tv, &len) < 0)
        return 0;
    return (long)tv.tv_sec * 1000L + (long)tv.tv_usec / 1000L;
}

static long monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000L + (long)ts.tv_nsec / 1000000L;
}

bool sock_wait_is_timed(fd_t fd_no, bool sending) {
    struct fd *sock FD_REF = f_get_retained(fd_no);
    if (sock == NULL || sock->ops != &socket_fdops || fd_is_netlink_stub(sock))
        return false;
    return sock_get_timeout_ms(sock->real_fd, sending ? SO_SNDTIMEO : SO_RCVTIMEO) > 0;
}

// Wait for a socket fd to become ready (readable or writable), with a
// bounded per-poll timeout so guest signals can interrupt even if the host
// thread is briefly suspended (iOS). Honors SO_RCVTIMEO / SO_SNDTIMEO as
// an overall deadline when set.
//
// Returns 0 when ready, _EINTR on guest signal, _EAGAIN on timeout expiry,
// or a negative errno on poll() error.
static int sock_wait_for(struct fd *sock, short events, int timeout_opt) {
    int real_fd = sock->real_fd;
    long timeout_ms = sock_get_timeout_ms(real_fd, timeout_opt);
    long start_ms = monotonic_ms();
    long deadline_ms = (timeout_ms > 0) ? (start_ms + timeout_ms) : 0;
    bool slow_logged = false;
    for (;;) {
        if (sock_wait_over())
            return _EINTR;
        // Checked at every poll below: a socket cut off meanwhile has a
        // fresh host socket behind it that would never become ready.
        if (sock_revoked(sock))
            return _ENETDOWN;
        if (events == POLLIN && sock_read_shut(sock))
            return 0;

        // Keep this shorter than exit_group's safety-valve window so helper
        // threads blocked in recv/recvmsg can observe SIGKILL/exiting and
        // leave cleanly instead of being detached as leaked host threads.
        int poll_ms = 50;
        if (deadline_ms > 0) {
            long remaining = deadline_ms - monotonic_ms();
            if (remaining <= 0) {
                printk("NETDIAG sock_wait(pid=%d comm=%.16s fd=%d ev=%#x) deadline-expired after %ldms\n",
                       current->pid, current->comm, real_fd, events, timeout_ms);
                return _EAGAIN;
            }
            if (remaining < poll_ms)
                poll_ms = (int)remaining;
        }

        struct pollfd pfd = { .fd = real_fd, .events = events };
        current->blocking = true;
        int pr = poll(&pfd, 1, poll_ms);
        int saved_errno = errno;
        current->blocking = false;
        if (current->exiting || current->group->doing_group_exit)
            return _EINTR;

        if (pr > 0)
            return 0;
        if (pr == 0) {
            // Log once if we're stuck > 3 seconds without any ready event
            if (!slow_logged && (monotonic_ms() - start_ms) >= 3000) {
                printk("NETDIAG sock_wait(pid=%d comm=%.16s fd=%d ev=%#x) no-event for 3s (timeout_opt_ms=%ld)\n",
                       current->pid, current->comm, real_fd, events, timeout_ms);
                slow_logged = true;
            }
            continue;
        }
        if (saved_errno == EINTR)
            continue;
        errno = saved_errno;
        printk("NETDIAG sock_wait(pid=%d comm=%.16s fd=%d ev=%#x) poll err=%d\n",
               current->pid, current->comm, real_fd, events, saved_errno);
        return errno_map();
    }
}

// The host's receives, counted for the signals about urgent data (fs/poll.c).
static bool receive_begins(struct fd *sock) {
    bool counted = atomic_load_explicit(&sock->async, memory_order_relaxed) != NULL;
    if (counted)
        atomic_fetch_add(&sock->async_reads[0], 1);
    return counted;
}
static void receive_ends(struct fd *sock, bool counted) {
    int saved = errno;
    if (counted)
        atomic_fetch_add(&sock->async_reads[1], 1);
    errno = saved;
}
// MSG_TRUNC asks for the length of a datagram that does not fit, which Darwin's
// receives do not tell: the length of the next one, or 0.
static ssize_t datagram_length(struct fd *sock, int flags) {
#ifdef __APPLE__
    int length = 0;
    socklen_t len = sizeof(length);
    if (flags & MSG_TRUNC && (sock->socket.type == SOCK_DGRAM_ || sock->socket.type == SOCK_RAW_) &&
            getsockopt(sock->real_fd, SOL_SOCKET, SO_NREAD, &length, &len) == 0)
        return length;
#else
    (void) sock, (void) flags;
#endif
    return 0;
}

// A TCP receive with MSG_TRUNC throws the bytes away: the guest's buffer stays
// as it is, and a Linux host leaves ours unwritten too.
static bool receive_discards(struct fd *sock, dword_t flags) {
    return (flags & MSG_TRUNC_) && sock->socket.type == SOCK_STREAM_ && sock->socket.domain != AF_LOCAL_;
}

static ssize_t host_recvfrom(struct fd *sock, void *buffer, size_t size, int flags, void *addr, socklen_t *len) {
    ssize_t whole = datagram_length(sock, flags);
    bool counted = receive_begins(sock);
    ssize_t res;
    if (sock_is_records(sock)) {
        struct iovec to = {buffer, size};
        struct msghdr msg = {.msg_name = addr, .msg_namelen = len != NULL ? *len : 0, .msg_iov = &to, .msg_iovlen = 1};
        res = record_receive(sock, &msg, flags);
        if (len != NULL)
            *len = msg.msg_namelen;
    } else {
        res = recvfrom(sock->real_fd, buffer, size, flags, addr, len);
    }
    receive_ends(sock, counted);
    return res >= 0 && (size_t) res == size && whole > res ? whole : res;
}
// MSG_TRUNC means nothing to a receive of Darwin (datagram_length).
#ifdef __APPLE__
#define HOST_RECEIVE_FLAGS ~MSG_TRUNC
#else
#define HOST_RECEIVE_FLAGS ~0
#endif

#ifdef __APPLE__
// A read of a Unix stream ends on Linux with the bytes that descriptors were
// sent with, and on Darwin before them if there were others in front.
static ssize_t receive_to_descriptors(struct fd *sock, struct msghdr *msg, void *control, size_t control_len, ssize_t res) {
    size_t got = (size_t) res;
    while (msg->msg_controllen == 0) {
        struct iovec rest[msg->msg_iovlen];
        size_t skip = got, count = 0, room = 0;
        for (size_t i = 0; i < (size_t) msg->msg_iovlen; i++) {
            struct iovec part = msg->msg_iov[i];
            size_t used = skip < part.iov_len ? skip : part.iov_len;
            skip -= used;
            if (part.iov_len == used)
                continue;
            rest[count++] = (struct iovec) {(char *) part.iov_base + used, part.iov_len - used};
            room += part.iov_len - used;
        }
        if (room == 0)
            break;
        struct msghdr more = {.msg_iov = rest, .msg_iovlen = (int) count, .msg_control = control, .msg_controllen = (socklen_t) control_len};
        ssize_t n = recvmsg(sock->real_fd, &more, MSG_DONTWAIT);
        if (n <= 0)
            break;
        got += (size_t) n;
        msg->msg_control = control;
        msg->msg_controllen = more.msg_controllen;
        msg->msg_flags |= more.msg_flags & MSG_CTRUNC;
    }
    return (ssize_t) got;
}
#endif

// The error that Linux gives once, after the last byte, when the peer of a Unix
// stream was closed without reading all it had been sent.
static bool sock_take_reset(struct fd *sock) {
    return atomic_load(&sock->socket.peer_reset) && atomic_exchange(&sock->socket.peer_reset, false);
}

static ssize_t host_recvmsg(struct fd *sock, struct msghdr *msg, int flags) {
    ssize_t whole = datagram_length(sock, flags);
    bool counted = receive_begins(sock);
    ssize_t res = sock_is_records(sock) ? record_receive(sock, msg, flags) : recvmsg(sock->real_fd, msg, flags & HOST_RECEIVE_FLAGS);
    receive_ends(sock, counted);
#ifdef __APPLE__
    // It gives back the flags of the call as well.
    msg->msg_flags &= MSG_TRUNC | MSG_CTRUNC | MSG_EOR | MSG_OOB;
#endif
    return res >= 0 && msg->msg_flags & MSG_TRUNC && whole > res ? whole : res;
}

static int sock_wait_readable(struct fd *sock) {
    return sock_wait_for(sock, POLLIN, SO_RCVTIMEO);
}

// MSG_WAITALL on a stream: the call goes on until the buffer is full, the
// stream ends or fails, or a signal comes.
static bool sock_waits_for_all(struct fd *sock, dword_t flags) {
    return (flags & MSG_WAITALL_) && !(flags & (MSG_PEEK_ | MSG_OOB_)) && sock->socket.type == SOCK_STREAM_;
}

int_t sys_recvfrom(fd_t sock_fd, addr_t buffer_addr, dword_t len, dword_t flags, addr_t sockaddr_addr, addr_t sockaddr_len_addr) {
    STRACE("recvfrom(%d, 0x%x, %d, %d, 0x%x, 0x%x)", sock_fd, buffer_addr, len, flags, sockaddr_addr, sockaddr_len_addr);
    struct fd *sock FD_REF = sock_getfd(sock_fd);
    if (sock == NULL)
        return sock_missing(sock_fd);
    if (sock_revoked(sock))
        return _ENETDOWN;
    if (fd_is_netlink_stub(sock))
        return netlink_recvfrom(sock, buffer_addr, len, flags, sockaddr_addr, sockaddr_len_addr);
    int real_flags = sock_flags_to_real(flags);
    if (real_flags < 0)
        return _EINVAL;
    uint_t sockaddr_len = 0;
    uint_t sockaddr_buffer_len = 0;
    if (sockaddr_len_addr != 0) {
        if (user_get(sockaddr_len_addr, sockaddr_buffer_len))
            return _EFAULT;
        if ((int_t) sockaddr_buffer_len < 0)
            return _EINVAL;
        sockaddr_len = sizeof(struct sockaddr_max_);
    }
#ifndef MSG_ERRQUEUE
    // No such queue on the host: it is always empty.
    if (flags & MSG_ERRQUEUE_)
        return _EAGAIN;
#endif

    // The most that Linux gives at once; Darwin refuses to be asked for more.
    if (len > 0x7ffff000)
        len = 0x7ffff000;
    char *buffer = malloc(len);
    if (len != 0 && buffer == NULL)
        return _ENOMEM;
    struct sockaddr_max_ sockaddr;

    // Determine whether this call should wait for data:
    //   * guest flags MSG_DONTWAIT → never wait (explicit)
    //   * fd has O_NONBLOCK set   → never wait (fd-level nonblock)
    //
    // The second case is critical: musl's res_msend creates UDP sockets
    // with SOCK_NONBLOCK and then calls recv(fd, buf, len, 0). It relies
    // on the kernel returning EAGAIN immediately on empty buffer to
    // terminate its "drain all pending responses" loop. If we wait when
    // the fd itself is nonblock, musl loops forever and DNS resolution
    // appears to hang. We check both the iSH-level fd flags and the host
    // fd's real flags, in case they diverge (e.g. set via fcntl only).
    int host_flags = fcntl(sock->real_fd, F_GETFL, 0);
    bool host_nonblock = (host_flags >= 0) && (host_flags & O_NONBLOCK);
    bool guest_nonblock = (sock->flags & O_NONBLOCK_) != 0;
    // Reading the error queue never waits either.
    bool should_wait = !(real_flags & MSG_DONTWAIT) && !guest_nonblock && !host_nonblock &&
        !(flags & MSG_ERRQUEUE_);
    bool wait_all = should_wait && sock_waits_for_all(sock, flags);

    // Try a nonblock recvfrom first (fast path — no host syscall overhead
    // when data is already buffered). Only if it returns EAGAIN and we
    // should wait do we fall back to the bounded-poll wait.
    ssize_t res;
    if (should_wait) {
        size_t got = 0;
        for (;;) {
            res = host_recvfrom(sock, buffer + got, len - got, real_flags | MSG_DONTWAIT,
                    sockaddr_addr != 0 ? (void *) &sockaddr : NULL,
                    sockaddr_len_addr != 0 ? &sockaddr_len : NULL);
            if (res >= 0) {
                got += (size_t) res;
                if (wait_all && res > 0 && got < len)
                    continue;
                res = (ssize_t) got;
                break;
            }
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                if (got > 0) {
                    res = (ssize_t) got;
                    break;
                }
                free(buffer);
                return errno_map();
            }
            // EAGAIN: no data yet. Wait (bounded) for readability or a
            // guest signal, then retry.
            if (sock_read_shut(sock)) {
                res = 0;
                sockaddr_len = 0;
                break;
            }
            int wr = sock_wait_readable(sock);
            if (wr < 0) {
                if (got > 0) {
                    res = (ssize_t) got;
                    break;
                }
                free(buffer);
                return wr;
            }
        }
    } else {
        res = host_recvfrom(sock, buffer, len, real_flags,
                sockaddr_addr != 0 ? (void *) &sockaddr : NULL,
                sockaddr_len_addr != 0 ? &sockaddr_len : NULL);
        if (res < 0) {
            free(buffer);
            return errno_map();
        }
    }
    // The shutdown that cut the socket off ended the wait (end of file).
    if (res == 0 && len != 0 && sock_revoked(sock)) {
        free(buffer);
        return _ENETDOWN;
    }
    if (res == 0 && len != 0 && sock_take_reset(sock)) {
        free(buffer);
        return _ECONNRESET;
    }

    // With MSG_TRUNC the length may be more than there was room for.
    if (res > 0 && !receive_discards(sock, flags) &&
            user_write(buffer_addr, buffer, (size_t) res < len ? (size_t) res : len)) {
        free(buffer);
        return _EFAULT;
    }
    free(buffer);
    if (sockaddr_addr != 0) {
        int err = sockaddr_write_sender(sock, res, sockaddr_addr, &sockaddr, sockaddr_buffer_len, &sockaddr_len);
        if (err < 0)
            return err;
    }
    if (sockaddr_len_addr != 0)
        if (user_put(sockaddr_len_addr, sockaddr_len))
            return _EFAULT;
    return res;
}

int_t sys_send(fd_t sock_fd, addr_t buf, dword_t len, int_t flags) {
    return sys_sendto(sock_fd, buf, len, flags, 0, 0);
}

int_t sys_recv(fd_t sock_fd, addr_t buf, dword_t len, int_t flags) {
    return sys_recvfrom(sock_fd, buf, len, flags, 0, 0);
}

// shutdown(SHUT_RD or SHUT_RDWR) on a listening socket. Linux stops
// listening, refuses new connections and ends every accept() waiting on it
// with EINVAL; Darwin answers ENOTCONN and wakes nothing. So the listener is
// replaced by a fresh socket of the same kind that does not listen (the
// descriptor keeps its number), and the threads waiting in accept() or poll
// are interrupted: they wait again on the fresh socket, which accept()
// refuses with EINVAL. A later listen() needs a new bind, where Linux keeps
// the old one.
static int sock_shutdown_listener(struct fd *sock, dword_t how) {
    struct sockaddr_storage name;
    socklen_t len = sizeof(name);
    int type = 0;
    socklen_t type_len = sizeof(type);
    if (getsockname(sock->real_fd, (struct sockaddr *) &name, &len) < 0 ||
            getsockopt(sock->real_fd, SOL_SOCKET, SO_TYPE, &type, &type_len) < 0)
        return errno_map();
    int fresh = socket(name.ss_family, type, 0);
    if (fresh < 0)
        return errno_map();
    int status_flags = fcntl(sock->real_fd, F_GETFL);
    int fd_flags = fcntl(sock->real_fd, F_GETFD);
    // Before the listener goes: Darwin ends the waits of accept() with
    // ECONNABORTED then, and they look here whether it still listens.
    sockrestart_end_listen(sock);
    if (dup2(fresh, sock->real_fd) < 0) {
        int saved = errno;
        sockrestart_begin_listen(sock);
        close(fresh);
        errno = saved;
        return errno_map();
    }
    close(fresh);
    if (status_flags >= 0)
        fcntl(sock->real_fd, F_SETFL, status_flags);
    if (fd_flags >= 0)
        fcntl(sock->real_fd, F_SETFD, fd_flags);
    sock->socket.listen_narrowed = 0;
    sock->socket.listen_shut = how + 1;
    poll_real_reattach(sock);
    poll_wakeup(sock, POLL_READ | POLL_WRITE | POLL_HUP);
    sockrestart_wake_listen_waiters();
    return 0;
}

// --- Sockets reachable from the network (net.listen) ---

static struct list exposed_sockets = LIST_INITIALIZER(exposed_sockets);

// Records a TCP or UDP socket bound, listening (how 1) or accepted (how 2)
// on an address that net.listen, while off, would not have kept: the
// unspecified address (but a UDP bind to port 0, a client's) or a network
// address. sockaddr is host format: the address a bind asked for, the
// listener's name, or an accepted connection's local address.
static void sock_note_exposed(struct fd *sock, const void *sockaddr, size_t len, uint8_t how) {
    bool udp;
    if (!sock_listen_covered(sock, &udp))
        return;
    struct net_policy_addr addr;
    uint16_t port;
    if (!sock_policy_dest(sockaddr, len, &addr, &port) || net_policy_listen(addr, port, udp) == NET_LISTEN_KEEP)
        return;
    lock(&exposed_lock);
    if (sock->socket.listen_exposed < how)
        sock->socket.listen_exposed = how;
    // net.listen may have been switched off since the caller's check, and
    // the switch's pass over the list may be over: then this socket is cut
    // off here (the caller holds a reference), as the pass would have.
    bool off = !sock_net_listen_allowed();
    if (off)
        list_remove_safe(&sock->socket.exposed_link);
    else if (list_null(&sock->socket.exposed_link))
        list_add(&exposed_sockets, &sock->socket.exposed_link);
    unlock(&exposed_lock);
    if (off)
        sock_revoke(sock);
}

static void sock_forget_exposed(struct fd *sock) {
    lock(&exposed_lock);
    list_remove_safe(&sock->socket.exposed_link);
    unlock(&exposed_lock);
}

// Puts a fresh socket of the same family and type, bound to nothing, in the
// place of the host socket (the descriptor keeps its number), so the old
// one's address stops receiving.
static int sock_replace_host_socket(struct fd *sock) {
    struct sockaddr_storage name;
    socklen_t len = sizeof(name);
    int type = 0;
    socklen_t type_len = sizeof(type);
    if (getsockname(sock->real_fd, (struct sockaddr *) &name, &len) < 0 ||
            getsockopt(sock->real_fd, SOL_SOCKET, SO_TYPE, &type, &type_len) < 0)
        return errno_map();
    int fresh = socket(name.ss_family, type, 0);
    if (fresh < 0)
        return errno_map();
    int status_flags = fcntl(sock->real_fd, F_GETFL);
    int fd_flags = fcntl(sock->real_fd, F_GETFD);
    int err = dup2(fresh, sock->real_fd) < 0 ? errno_map() : 0;
    close(fresh);
    if (err < 0)
        return err;
    if (status_flags >= 0)
        fcntl(sock->real_fd, F_SETFL, status_flags);
    if (fd_flags >= 0)
        fcntl(sock->real_fd, F_SETFD, fd_flags);
    poll_real_reattach(sock);
    return 0;
}

// One exposed socket, when net.listen is switched off. A listener stops
// listening as after shutdown() (accept ends with EINVAL, and a later
// listen() goes to loopback). An unconnected UDP socket loses its address
// to a fresh host socket; an accepted connection is shut down. Both are
// marked, so that their waits end and every later send or receive fails
// with ENETDOWN. Outgoing connections and connected UDP sockets stay.
static void sock_revoke(struct fd *sock) {
    bool udp;
    if (!sock_listen_covered(sock, &udp))
        return;
    if (!udp && sock_listening(sock)) {
        sock_shutdown_listener(sock, 2);
        printk("NETPOLICY closed a listener (net.listen switched off)\n");
        return;
    }
    struct sockaddr_storage peer;
    socklen_t peer_len = sizeof(peer);
    bool connected = getpeername(sock->real_fd, (struct sockaddr *) &peer, &peer_len) == 0;
    if (udp ? connected : sock->socket.listen_exposed != 2)
        return;
    __atomic_store_n(&sock->socket.net_revoked, true, __ATOMIC_RELEASE);
    // Wakes a host read blocked on the socket (on Darwin only for a
    // connection: an unconnected UDP socket refuses shutdown there, and its
    // waits end at their next check of net_revoked).
    shutdown(sock->real_fd, SHUT_RDWR);
    if (udp)
        sock_replace_host_socket(sock);
    poll_wakeup(sock, POLL_READ | POLL_WRITE | POLL_HUP | POLL_ERR);
    printk("NETPOLICY cut off a %s (net.listen switched off)\n", udp ? "UDP socket" : "connection");
}

// A reference unless the last one is already being dropped (fd_close of
// the socket is then waiting for exposed_lock to unlink it).
static bool sock_try_retain(struct fd *fd) {
    unsigned n = atomic_load(&fd->refcount);
    while (n != 0) {
        if (atomic_compare_exchange_weak(&fd->refcount, &n, n + 1))
            return true;
    }
    return false;
}

static void sock_revoke_exposed(void) {
    struct fd **socks = NULL;
    size_t count = 0, capacity = 0;
    lock(&exposed_lock);
    struct fd *sock, *tmp;
    list_for_each_entry_safe(&exposed_sockets, sock, tmp, socket.exposed_link) {
        if (count == capacity) {
            size_t grown = capacity ? capacity * 2 : 16;
            struct fd **more = realloc(socks, grown * sizeof(*more));
            if (more == NULL)
                break;
            socks = more;
            capacity = grown;
        }
        if (!sock_try_retain(sock))
            continue;
        list_remove(&sock->socket.exposed_link);
        socks[count++] = sock;
    }
    unlock(&exposed_lock);
    // Host calls and the releases (maybe the last) outside the lock.
    for (size_t i = 0; i < count; i++) {
        sock_revoke(socks[i]);
        fd_close(socks[i]);
    }
    free(socks);
}

int_t sys_shutdown(fd_t sock_fd, dword_t how) {
    STRACE("shutdown(%d, %d)", sock_fd, how);
    struct fd *sock FD_REF = sock_getfd(sock_fd);
    if (sock == NULL)
        return sock_missing(sock_fd);
    if (how > 2)
        return _EINVAL;
    if (sock_listening(sock)) {
        // SHUT_WR alone leaves a listener as it is on Linux.
        if (how == 1)
            return 0;
        return sock_shutdown_listener(sock, how);
    }
    if (sock->socket.type == SOCK_DGRAM_ && how != 1) {
        struct sock_kept *kept = sock_kept_get(sock, true);
        if (kept == NULL)
            return _ENOMEM;
        atomic_store(&kept->read_shut, true);
    }
    int err = shutdown(sock->real_fd, how);
    if (err < 0)
        return errno_map();
    return 0;
}

#define DEFAULT_TCP_CONGESTION "cubic"

int_t sys_setsockopt(fd_t sock_fd, dword_t level, dword_t option, addr_t value_addr, dword_t value_len) {
    STRACE("setsockopt(%d, %d, %d, 0x%x, %d)", sock_fd, level, option, value_addr, value_len);
    struct fd *sock FD_REF = sock_getfd(sock_fd);
    if (sock == NULL)
        return sock_missing(sock_fd);

    if ((int_t) value_len < 0 || value_len > 65536)
        return _EINVAL;
    char *value = NULL;
    if (value_len != 0) {
        value = malloc(value_len);
        if (value == NULL)
            return _ENOMEM;
        if (user_read(value_addr, value, value_len)) {
            free(value);
            return _EFAULT;
        }
    }

    int ret = 0;

    // Tailscale's Linux netns path requests SO_BINDTODEVICE. Keep this
    // compatibility opt-in with netlink; honour the binding rather than silently
    // ignoring it. Darwin takes an interface index instead of a Linux name.
    if (level == SOL_SOCKET_ && option == 25 && ish_netlink_stub_enabled()) {
        ret = _EINVAL;
        if (value_len > IF_NAMESIZE)
            goto out;
        char name[IF_NAMESIZE + 1] = {0};
        if (value_len != 0)
            memcpy(name, value, value_len);
#ifdef __APPLE__
        unsigned index = name[0] ? if_nametoindex(name) : 0;
        ret = _ENODEV;
        if (name[0] && !index)
            goto out;
        int result;
        ret = _EOPNOTSUPP;
        if (sock->socket.domain == AF_INET_)
            result = setsockopt(sock->real_fd, IPPROTO_IP, IP_BOUND_IF, &index, sizeof(index));
        else if (sock->socket.domain == AF_INET6_)
            result = setsockopt(sock->real_fd, IPPROTO_IPV6, IPV6_BOUND_IF, &index, sizeof(index));
        else
            goto out;
#else
        int result = setsockopt(sock->real_fd, SOL_SOCKET, SO_BINDTODEVICE, name, strlen(name) + 1);
#endif
        ret = result < 0 ? errno_map() : 0;
        goto out;
    }

    // ICMP6_FILTER can only be set on real SOCK_RAW
    if (level == IPPROTO_ICMPV6 && option == ICMP6_FILTER_)
        goto out;
#if defined(__APPLE__)
    // TCP_CORK on a Darwin host is kept in the socket and not given to the
    // host. Cork is a hint to batch partial segments: sending at once, as
    // the host then does, is correct, only less batched. Darwin's
    // TCP_NOPUSH is not used, because clearing it need not send what it
    // held, where removing the cork on Linux sends it at once (nginx
    // uncorks a keep-alive response and waits for the next request).
    // The checks and errors are Linux's. (A Linux host is given TCP_CORK.)
    if (level == IPPROTO_TCP && option == TCP_CORK_) {
        if (!sock_is_tcp(sock)) {
            ret = sock->socket.domain == AF_LOCAL_ ? _EOPNOTSUPP : _ENOPROTOOPT;
            goto out;
        }
        if (value_len < sizeof(int)) {
            ret = _EINVAL;
            goto out;
        }
        int on;
        memcpy(&on, value, sizeof(on));
        sock->socket.corked = on != 0;
        goto out;
    }
#endif
    int kept_i = sock_kept_find(level, option);
    if (kept_i >= 0) {
        ret = sock_kept_check(sock, level);
        if (ret < 0)
            goto out;
        // An IP option may be a single byte.
        int asked = 0;
        ret = _EINVAL;
        if (value_len >= sizeof(asked))
            memcpy(&asked, value, sizeof(asked));
        else if (level == IPPROTO_IP && value_len >= 1)
            asked = *(unsigned char *) value;
        else
            goto out;
        if ((option == IP_MTU_DISCOVER_ && level == IPPROTO_IP && (asked < 0 || asked > 5)) ||
                (level == IPPROTO_TCP && option == TCP_USER_TIMEOUT_ && asked < 0))
            goto out;
        struct sock_kept *kept = sock_kept_get(sock, true);
        ret = _ENOMEM;
        if (kept == NULL)
            goto out;
        atomic_store(&kept->values[kept_i], asked);
        atomic_fetch_or(&kept->set, 1u << kept_i);
        ret = 0;
        goto out;
    }
    // The sender's credentials with every message (see scm_attach).
    if (level == SOL_SOCKET_ && option == SO_PASSCRED_) {
        int on;
        ret = _EINVAL;
        if (value_len < sizeof(on))
            goto out;
        ret = _EOPNOTSUPP;
        if (sock->socket.domain != AF_LOCAL_)
            goto out;
        memcpy(&on, value, sizeof(on));
        struct sock_kept *kept = sock_kept_get(sock, true);
        ret = _ENOMEM;
        if (kept == NULL)
            goto out;
        atomic_store(&kept->passcred, on != 0);
        if (on)
            atomic_store(&scm_creds_wanted, true);
        ret = 0;
        goto out;
    }
    // TCP_CONGESTION also has no equivalent on Darwin
#if defined(__APPLE__)
    if (level == IPPROTO_TCP && option == TCP_CONGESTION_) {
        size_t default_len = strlen(DEFAULT_TCP_CONGESTION);
        bool has_nul = value_len == default_len + 1 && value[default_len] == '\0';
        bool same_len = value_len == default_len || has_nul;
        if (same_len && memcmp(value, DEFAULT_TCP_CONGESTION, default_len) == 0)
            goto out;
        ret = _ENOENT;
        goto out;
    }
#endif

    // Joining a multicast group receives from the network: refused while
    // net.listen is off. (Joins are not passed to the host in any case.)
    if (((level == IPPROTO_IP && (option == 35 || option == 39)) || (level == IPPROTO_IPV6 && option == 20) ||
            ((level == IPPROTO_IP || level == IPPROTO_IPV6) && (option == 42 || option == 46))) &&
            (sock->socket.domain == AF_INET_ || sock->socket.domain == AF_INET6_) && !sock_net_listen_allowed()) {
        sock_listen_refused("join a multicast group");
        ret = _EACCES;
        goto out;
    }

    // The same limits, for those who may go past the system's.
    bool forced = false;
    if (level == SOL_SOCKET_ && (option == SO_SNDBUFFORCE_ || option == SO_RCVBUFFORCE_)) {
        if (!superuser()) {
            ret = _EPERM;
            goto out;
        }
        option = option == SO_SNDBUFFORCE_ ? SO_SNDBUF_ : SO_RCVBUF_;
        forced = true;
    }
    (void) forced; // only a Darwin host asks
    int real_opt = sock_opt_to_real(option, level);
    if (real_opt < 0) {
        ret = level != SOL_SOCKET_ && sock->socket.domain == AF_LOCAL_ ? _EOPNOTSUPP : _ENOPROTOOPT;
        goto out;
    }
    int real_level = sock_level_to_real(level);
    if (level == SOL_SOCKET_ && value_len < sizeof(dword_t)) {
        ret = _EINVAL;
        goto out;
    }

    // 0 means the option is not implemented, but things rely on it, so we
    // should just ignore attempts to set it.
    if (real_opt == 0)
        goto out;

#if defined(__APPLE__)
    // Linux makes room for twice what is asked, and says so when it is read
    // back; what it is asked for ends at net.core.wmem_max, unless forced.
    if (real_level == SOL_SOCKET && (real_opt == SO_SNDBUF || real_opt == SO_RCVBUF)) {
        int size;
        memcpy(&size, value, sizeof(size));
        int least = real_opt == SO_SNDBUF ? 2304 : 1152, most = forced ? INT_MAX / 2 : 212992;
        size = (size < 0 || size > most ? most : size < least ? least : size) * 2;
        memcpy(value, &size, sizeof(size));
        value_len = sizeof(size);
    }
    // Darwin keeps this time as hundredths of a second in 16 bits.
    struct linger linger;
    if (level == SOL_SOCKET_ && option == SO_LINGER_ && value_len >= sizeof(linger)) {
        memcpy(&linger, value, sizeof(linger));
        if (linger.l_linger < 0 || linger.l_linger > INT16_MAX / 100)
            linger.l_linger = INT16_MAX / 100;
        memcpy(value, &linger, sizeof(linger));
    }
#endif
    int err = setsockopt(sock->real_fd, real_level, real_opt, value, value_len);
    if (err < 0)
        ret = errno_map();
#ifdef __APPLE__
    // Darwin takes no option for a connection that is over, which a server
    // sees when its client was faster: Linux does, and programs count on it.
    if (ret == _EINVAL && sock_is_tcp(sock)) {
        struct pollfd over = {.fd = sock->real_fd, .events = POLLIN};
        if (poll(&over, 1, 0) > 0 && over.revents & (POLLHUP | POLLERR))
            ret = 0;
    }
#endif

out:
    free(value);
    return ret;
}

int_t sys_getsockopt(fd_t sock_fd, dword_t level, dword_t option, addr_t value_addr, addr_t len_addr) {
    STRACE("getsockopt(%d, %d, %d, %#x, %#x)", sock_fd, level, option, value_addr, len_addr);
    struct fd *sock FD_REF = sock_getfd(sock_fd);
    if (sock == NULL)
        return sock_missing(sock_fd);
    dword_t value_len;
    if (user_get(len_addr, value_len))
        return _EFAULT;
    dword_t buffer_len = value_len;
    if ((int_t) buffer_len < 0)
        return _EINVAL;

    // Zeroed, so that bytes a host option does not fill are never heap
    // contents; no option is longer than this bound.
    if (buffer_len > 65536)
        buffer_len = 65536;
    char *value = NULL;
    // Room for any fixed answer, which is cut to the guest's length.
    value = calloc(1, buffer_len < sizeof(struct ucred_) ? sizeof(struct ucred_) : buffer_len);
    if (value == NULL)
        return _ENOMEM;

    int ret = 0;

    if (level == SOL_SOCKET_ && (option == SO_DOMAIN_ || option == SO_TYPE_ || option == SO_PROTOCOL_ ||
                option == SO_ACCEPTCONN_)) {
        dword_t *value_p = (dword_t *) value;
        if (option == SO_DOMAIN_)
            *value_p = sock->socket.domain;
        else if (option == SO_TYPE_)
            *value_p = sock->socket.type;
        else if (option == SO_PROTOCOL_)
            // One made with protocol 0 has the only one of its type.
            *value_p = sock->socket.protocol != 0 || sock->socket.domain == AF_LOCAL_ ? sock->socket.protocol :
                sock->socket.type == SOCK_STREAM_ ? IPPROTO_TCP : IPPROTO_UDP;
        else
            *value_p = sock_listening(sock);
        value_len = buffer_len < sizeof(*value_p) ? buffer_len : sizeof(*value_p);
    } else if (sock_kept_find(level, option) >= 0) {
        int kept_i = sock_kept_find(level, option);
        ret = sock_kept_check(sock, level);
        if (ret < 0)
            goto out;
        struct sock_kept *kept = sock_kept_get(sock, false);
        int asked = kept != NULL && atomic_load(&kept->set) & 1u << kept_i ?
            atomic_load(&kept->values[kept_i]) : sock_kept_options[kept_i].first;
        memcpy(value, &asked, sizeof(asked));
        value_len = buffer_len < sizeof(asked) ? buffer_len : sizeof(asked);
    } else if (level == SOL_SOCKET_ && option == SO_PASSCRED_) {
        if (sock->socket.domain != AF_LOCAL_) {
            ret = _EOPNOTSUPP;
            goto out;
        }
        *(dword_t *) value = sock_passcred(sock);
        value_len = buffer_len < sizeof(dword_t) ? buffer_len : sizeof(dword_t);
    } else if (level == SOL_SOCKET_ && option == SO_PEERCRED_) {
        struct ucred_ *cred = (struct ucred_ *) value;
        // Not paired yet (accept() has not run): no peer to report, as
        // before pairing existed; never wait here.
        lock(&peer_lock);
        if (sock->socket.domain != AF_LOCAL_ || sock->socket.unix_peer == NULL) {
            cred->pid = 0;
            cred->uid = cred->gid = -1;
        } else {
            *cred = sock->socket.unix_peer->socket.unix_cred;
        }
        unlock(&peer_lock);
        value_len = buffer_len < sizeof(*cred) ? buffer_len : sizeof(*cred);
    } else if (level == SOL_SOCKET_ && option == SO_ERROR_) {
        int real_error;
        socklen_t real_error_len = sizeof(real_error);
        int err = getsockopt(sock->real_fd, SOL_SOCKET, SO_ERROR, &real_error, &real_error_len);
        if (err < 0) {
            ret = errno_map();
            goto out;
        }
        // XNU leaves EBADF as the pending error of a connection iOS took
        // away from a suspended app, on a descriptor that is still good: on
        // Linux that is a connection reset, which a client that reconnects
        // waits for (ssh printed "Bad file descriptor"). read and write on
        // such a socket already say ECONNRESET (sock_translate_err).
        if (real_error == EBADF)
            real_error = ECONNRESET;
        *(dword_t *) value = real_error == 0 ? 0 : -err_map(real_error);
        value_len = buffer_len < sizeof(dword_t) ? buffer_len : sizeof(dword_t);
    } else if (level == IPPROTO_TCP && option == TCP_CORK_) {
        // Linux reports 0 or 1, in up to an int's bytes. On a Darwin host
        // the value is the one kept in the socket (sys_setsockopt).
#if defined(__APPLE__)
        if (!sock_is_tcp(sock)) {
            ret = _EOPNOTSUPP;
            goto out;
        }
        int on = sock->socket.corked;
#else
        int on = 0;
        socklen_t on_len = sizeof(on);
        if (getsockopt(sock->real_fd, IPPROTO_TCP, sock_opt_to_real(TCP_CORK_, IPPROTO_TCP), &on, &on_len) < 0) {
            ret = errno_map();
            goto out;
        }
#endif
        dword_t corked = on != 0;
        value_len = buffer_len < sizeof(corked) ? buffer_len : sizeof(corked);
        if (value_len != 0)
            memcpy(value, &corked, value_len);
    } else if (level == IPPROTO_TCP && option == TCP_CONGESTION_) {
        value_len = strlen(DEFAULT_TCP_CONGESTION);
        size_t copy_len = buffer_len < value_len ? buffer_len : value_len;
        if (copy_len != 0)
            memcpy(value, DEFAULT_TCP_CONGESTION, copy_len);
#if defined(__APPLE__)
    } else if (level == IPPROTO_TCP && option == TCP_INFO_) {
        // This one's fun. On Linux, the struct is not ABI dependent, so no
        // special handling is needed. On Darwin, the struct is completely
        // different and has a different sockopt name.
        struct tcp_connection_info conn_info;
        socklen_t conn_info_size = sizeof(conn_info);
        int err = getsockopt(sock->real_fd, IPPROTO_TCP, TCP_CONNECTION_INFO, &conn_info, &conn_info_size);
        if (err < 0) {
            ret = errno_map();
            goto out;
        }

        // The possible keys for this table are in netinet/tcp_fsm.h, but that
        // header isn't available on iOS, only macOS.
        static const uint8_t tcp_state_table[] = {
            7, // TCPS_CLOSED
            10, // TCPS_LISTEN
            2, // TCPS_SYN_SENT
            3, // TCPS_SYN_RECEIVED
            1, // TCPS_ESTABLISHED
            8, // TCPS_CLOSE_WAIT
            4, // TCPS_FIN_WAIT_1
            11, // TCPS_CLOSING
            9, // TCPS_LAST_ACK
            5, // TCPS_FIN_WAIT_2
            6, // TCPS_TIME_WAIT
        };
        struct tcp_info_ info = {
            .state = tcp_state_table[conn_info.tcpi_state],
            .options = conn_info.tcpi_options,
            .snd_wscale = conn_info.tcpi_snd_wscale,
            .rcv_wscale = conn_info.tcpi_rcv_wscale,

            .rto = conn_info.tcpi_rto * 1000,
            .snd_mss = conn_info.tcpi_maxseg,

            .rtt = conn_info.tcpi_srtt * 1000,
            .rttvar = conn_info.tcpi_rttvar * 1000,
            .snd_ssthresh = conn_info.tcpi_snd_ssthresh,
            .snd_cwnd = conn_info.tcpi_snd_cwnd / conn_info.tcpi_maxseg,

            // https://lkml.org/lkml/2017/4/24/923
            .total_retrans = conn_info.tcpi_txretransmitpackets,
        };
        value_len = sizeof(struct tcp_info_);
        size_t copy_len = buffer_len < value_len ? buffer_len : value_len;
        if (copy_len != 0)
            memcpy(value, &info, copy_len);
#endif
    } else {
        int real_opt = sock_opt_to_real(option, level);
        if (real_opt < 0) {
            bool level_known = level == SOL_SOCKET_ || (sock->socket.domain != AF_LOCAL_ &&
                (level == IPPROTO_IP || level == IPPROTO_IPV6 || level == IPPROTO_TCP));
            ret = level_known ? _ENOPROTOOPT : _EOPNOTSUPP;
            goto out;
        }
        int real_level = sock_level_to_real(level);

        socklen_t real_value_len = buffer_len;
        int err = 0;
        if (real_opt == 0) // accepted and ignored by setsockopt: off
            real_value_len = buffer_len < sizeof(dword_t) ? buffer_len : sizeof(dword_t);
        else
            err = getsockopt(sock->real_fd, real_level, real_opt, value, &real_value_len);
        if (err < 0) {
            ret = errno_map();
            goto out;
        }
#ifdef __APPLE__
        // On is a bit of the socket's flags there, and 1 on Linux.
        if (real_value_len == sizeof(dword_t) && ((level == IPPROTO_TCP && option == TCP_NODELAY_) ||
                (level == SOL_SOCKET_ && (option == SO_REUSEADDR_ || option == SO_REUSEPORT_ || option == SO_KEEPALIVE_ ||
                option == SO_BROADCAST_ || option == SO_OOBINLINE_ || option == SO_DONTROUTE_ || option == SO_TIMESTAMP_))))
            *(dword_t *) value = *(dword_t *) value != 0;
#endif
        value_len = real_value_len;
    }

    if (user_put(len_addr, value_len)) {
        ret = _EFAULT;
        goto out;
    }
    size_t write_len = buffer_len < value_len ? buffer_len : value_len;
    if (write_len != 0 && user_write(value_addr, value, write_len))
        ret = _EFAULT;

out:
    free(value);
    return ret;
}

#ifdef GUEST_ARM64
#define cmsghdr_guest cmsghdr64_
#define CMSG_NXTHDR_GUEST CMSG_NXTHDR64_
#else
#define cmsghdr_guest cmsghdr_
#define CMSG_NXTHDR_GUEST CMSG_NXTHDR_
#endif

// --- Descriptors in flight (SCM_RIGHTS) ---
//
// A guest message passing descriptors carries one host descriptor of our
// own: the read end of a fresh pipe. Its identity (device and inode) names
// the guest descriptors, kept in scm_in_flight until a receiver finds it
// among the descriptors the host hands over. So the message that carried
// them, and nothing else, brings them: whatever socket it went through
// (connected or not, stream or datagram), in whatever order messages are
// sent and received, peeked or not. A receiver that peeks takes copies and
// leaves the entry; one that receives takes it out.
//
// The pipe's write end stays here. When the host destroys the message
// unread (the receiving socket was closed, or read() or a receive without
// room for control data discarded it), the write end reports that no reader
// is left, and scm_sweep releases the guest descriptors. Descriptors are
// released only outside scm_lock and any socket lock: releasing a socket
// in flight closes it, which sweeps again.
static lock_t scm_lock = LOCK_INITIALIZER;
static struct list scm_in_flight = {&scm_in_flight, &scm_in_flight};

// Each message in flight costs the app one descriptor (the pipe's write
// end). Linux bounds descriptors in flight per user (RLIMIT_NOFILE, then
// ETOOMANYREFS); here messages are bounded per sending process, and in all
// as a backstop for the app's own descriptor table.
#define SCM_IN_FLIGHT_MAX 512
#define SCM_IN_FLIGHT_PROCESS_MAX 128

// Caller holds scm_lock. Publication counts each descriptor's reference as
// one held in flight (fd->scm_refs), for the collector. The entry stays the
// sender's (sending) until its host send has returned: nobody else frees it
// before (sock_close and the collector leave it; a receiver cannot have it).
static uint64_t scm_next_id;
static void scm_publish_locked(struct scm *scm) {
    scm->id = ++scm_next_id;
    scm->sending = true;
    list_add_tail(&scm_in_flight, &scm->link);
    for (unsigned i = 0; i < scm->num_fds; i++)
        atomic_fetch_add(&scm->fds[i]->scm_refs, 1);
}

static void scm_unpublish_locked(struct scm *scm) {
    list_remove(&scm->link);
    for (unsigned i = 0; i < scm->num_fds; i++)
        if (scm->fds[i] != NULL)
            atomic_fetch_sub(&scm->fds[i]->scm_refs, 1);
}

static void scm_free(struct scm *scm) {
    for (unsigned i = 0; i < scm->num_fds; i++)
        if (scm->fds[i] != NULL)
            fd_close(scm->fds[i]);
    if (scm->keep >= 0)
        close(scm->keep);
    free(scm);
}

static void scm_sweep(void) {
    struct list gone;
    list_init(&gone);
    struct scm *scm, *tmp;
    lock(&scm_lock);
    size_t count = 0;
    list_for_each_entry(&scm_in_flight, scm, link)
        count++;
    struct pollfd *polls = count != 0 ? malloc(count * sizeof(*polls)) : NULL;
    if (polls != NULL) {
        size_t i = 0;
        list_for_each_entry(&scm_in_flight, scm, link)
            polls[i++] = (struct pollfd) {.fd = scm->keep, .events = POLLOUT};
        // A pipe with no reader left: POLLERR on Linux, POLLHUP on Darwin.
        if (poll(polls, (nfds_t) count, 0) > 0) {
            i = 0;
            list_for_each_entry_safe(&scm_in_flight, scm, tmp, link) {
                if (polls[i++].revents & (POLLERR | POLLHUP)) {
                    scm_unpublish_locked(scm);
                    list_add_tail(&gone, &scm->link);
                }
            }
        }
        free(polls);
    }
    unlock(&scm_lock);
    list_for_each_entry_safe(&gone, scm, tmp, link) {
        list_remove(&scm->link);
        scm_free(scm);
    }
}

// The entry a host descriptor received with a message names, or NULL. With
// peek the entry stays and *copy gets new references to its descriptors;
// otherwise it is taken out and returned.
static struct scm *scm_claim(int host_fd, bool peek) {
    struct stat info;
    if (fstat(host_fd, &info) < 0)
        return NULL;
    struct scm *found = NULL, *scm;
    lock(&scm_lock);
    list_for_each_entry(&scm_in_flight, scm, link) {
        if (scm->dev == info.st_dev && scm->ino == info.st_ino) {
            found = scm;
            break;
        }
    }
    if (found != NULL && peek) {
        struct scm *copy = malloc(sizeof(struct scm) + found->num_fds * sizeof(struct fd *));
        if (copy != NULL) {
            copy->keep = -1;
            copy->cred = found->cred;
            copy->num_fds = found->num_fds;
            for (unsigned i = 0; i < found->num_fds; i++)
                copy->fds[i] = fd_retain(found->fds[i]);
        }
        found = copy;
    } else if (found != NULL) {
        scm_unpublish_locked(found);
    }
    unlock(&scm_lock);
    return found;
}

// Makes the host message *msg carry the entry: gives it its pipe, names that
// in control, and publishes it before the send, since the receiver may look at
// once. *carrier is the host descriptor in the message.
static int scm_attach(struct fd *sock, struct scm *scm, struct msghdr *msg, char *control, int *carrier) {
    int ends[2];
    struct stat info;
    if (pipe(ends) < 0)
        return errno_map();
    fcntl(ends[0], F_SETFD, FD_CLOEXEC);
    fcntl(ends[1], F_SETFD, FD_CLOEXEC);
    if (fstat(ends[0], &info) < 0) {
        int err = errno_map();
        close(ends[0]);
        close(ends[1]);
        return err;
    }
    // Before scm->keep is set: scm_free closes that.
    lock(&peer_lock);
    lock(&scm_lock);
    // The receiving socket (known for a socket pair or a connected stream,
    // for the collector of sockets passed in circles) is taken in the same
    // critical section: sock_close clears it under both locks, so it never
    // points at a closed socket.
    unsigned total = 0, mine = 0;
    struct scm *other;
    list_for_each_entry(&scm_in_flight, other, link) {
        total++;
        mine += other->sender == scm->sender;
    }
    if (total >= SCM_IN_FLIGHT_MAX || mine >= SCM_IN_FLIGHT_PROCESS_MAX) {
        unlock(&scm_lock);
        unlock(&peer_lock);
        close(ends[0]);
        close(ends[1]);
        return _ETOOMANYREFS;
    }
    if (msg->msg_name == NULL)
        scm->receiver = sock->socket.unix_peer;
    scm->dev = info.st_dev;
    scm->ino = info.st_ino;
    scm->keep = ends[1];
    scm_publish_locked(scm);
    unlock(&scm_lock);
    unlock(&peer_lock);

    *carrier = ends[0];
    msg->msg_control = control;
    msg->msg_controllen = CMSG_SPACE(sizeof(int));
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), carrier, sizeof(int));
    return 0;
}

// The host send is done: the entry belongs to the message now (the receiver
// or scm_sweep frees it), and the pipe's read end is in flight. A receiver may
// already have taken the entry: it is found by its id.
static void scm_sent(uint64_t id, int carrier) {
    struct scm *entry;
    lock(&scm_lock);
    list_for_each_entry(&scm_in_flight, entry, link) {
        if (entry->id == id) {
            entry->sending = false;
            break;
        }
    }
    unlock(&scm_lock);
    close(carrier);
}

// It was not sent: nobody can have found the entry.
static void scm_not_sent(struct scm *scm, int carrier) {
    lock(&scm_lock);
    scm_unpublish_locked(scm);
    unlock(&scm_lock);
    close(carrier);
    scm_free(scm);
}

static struct scm *scm_new(unsigned room) {
    struct scm *scm = malloc(sizeof(struct scm) + room * sizeof(struct fd *));
    if (scm == NULL)
        return NULL;
    scm->sender = current->tgid;
    scm->receiver = NULL;
    scm->keep = -1;
    scm->num_fds = 0;
    fill_cred(&scm->cred);
    return scm;
}

// Whether the receiver of a message has asked who sends it (SO_PASSCRED), as
// far as that is known: a datagram may go to anybody.
static bool scm_wants_creds(struct fd *sock) {
    if (sock->socket.domain != AF_LOCAL_ || !atomic_load(&scm_creds_wanted))
        return false;
    lock(&peer_lock);
    struct fd *peer = sock->socket.unix_peer;
    bool wants = peer != NULL ? sock_passcred(peer) : sock->socket.type == SOCK_DGRAM_;
    unlock(&peer_lock);
    return wants;
}

// host_send, with the sender's credentials if the receiver wants them. Without
// room for them the message goes all the same.
static ssize_t host_sendto(struct fd *sock, const void *buf, size_t size, int real_flags, dword_t flags,
        void *name, socklen_t name_len) {
    struct scm *scm = scm_wants_creds(sock) ? scm_new(0) : NULL;
    if (scm != NULL) {
        scm_sweep();
        struct iovec iov = {(void *) buf, size};
        struct msghdr msg = {.msg_name = name, .msg_namelen = name_len, .msg_iov = &iov, .msg_iovlen = 1};
        char control[CMSG_SPACE(sizeof(int))] = {};
        int carrier;
        if (scm_attach(sock, scm, &msg, control, &carrier) == 0) {
            uint64_t id = scm->id;
            ssize_t res = host_sendmsg(sock, &msg, real_flags, flags);
            int err = errno;
            if (res < 0)
                scm_not_sent(scm, carrier);
            else
                scm_sent(id, carrier);
            errno = err;
            return res;
        }
        scm_free(scm);
    }
    return host_send(sock, buf, size, real_flags, flags, name, name_len);
}

int_t sys_sendmsg(fd_t sock_fd, addr_t msghdr_addr, int_t flags) {
    int err;
    STRACE("sendmsg(%d, %#x, %d)", sock_fd, msghdr_addr, flags);
    struct fd *sock FD_REF = sock_getfd(sock_fd);
    if (sock == NULL)
        return sock_missing(sock_fd);
    if (sock_revoked(sock))
        return _ENETDOWN;

    if (fd_is_netlink_stub(sock))
        return netlink_stub_sendmsg(sock, msghdr_addr, flags);

    // Read the guest msghdr struct into our internal 32-bit representation
    struct msghdr msg;
    struct msghdr_ msg_fake;
#ifdef GUEST_ARM64
    struct msghdr64_ msg_fake64;
    if (user_get(msghdr_addr, msg_fake64))
        return _EFAULT;
    msg_fake.msg_name = (addr_t)msg_fake64.msg_name;
    msg_fake.msg_namelen = msg_fake64.msg_namelen;
    msg_fake.msg_iov = (addr_t)msg_fake64.msg_iov;
    msg_fake.msg_iovlen = (uint_t)msg_fake64.msg_iovlen;
    msg_fake.msg_control = (addr_t)msg_fake64.msg_control;
    msg_fake.msg_controllen = (uint_t)msg_fake64.msg_controllen;
    msg_fake.msg_flags = msg_fake64.msg_flags;
#else
    if (user_get(msghdr_addr, msg_fake))
        return _EFAULT;
#endif
    if ((int_t) msg_fake.msg_namelen < 0)
        return _EINVAL;
    if (msg_fake.msg_iovlen > 1024)
        return _EMSGSIZE;
    if (msg_fake.msg_iovlen != 0 && msg_fake.msg_iov == 0)
        return _EFAULT;
    if (sock_is_records(sock) || (sock->socket.type == SOCK_STREAM_ && sock->socket.domain != AF_LOCAL_))
        msg_fake.msg_name = 0; // the connection has its peer

    // msg_name
    struct sockaddr_max_ msg_name;
    if (msg_fake.msg_name != 0) {
        int err = sockaddr_read(msg_fake.msg_name, &msg_name, &msg_fake.msg_namelen);
        if (err < 0)
            return err;
        if (sock->socket.type == SOCK_DGRAM_ && unix_type_differs(sock, &msg_name, msg_fake.msg_namelen))
            return _EPROTOTYPE;
        if (sock_policy_refuses(&msg_name, msg_fake.msg_namelen))
            return _EPERM;
        msg.msg_name = &msg_name;
        msg.msg_namelen = msg_fake.msg_namelen;
    } else {
        if (sock_policy_refuses_peer(sock))
            return _EPERM;
        msg.msg_name = NULL;
        msg.msg_namelen = 0;
    }

    // msg_iovec: the guest's elements, then one bounded host buffer.
    struct send_vec vec[msg_fake.msg_iovlen ? msg_fake.msg_iovlen : 1];
#ifdef GUEST_ARM64
    struct iovec64_ msg_iov_fake64[msg_fake.msg_iovlen ? msg_fake.msg_iovlen : 1];
    if (msg_fake.msg_iovlen && user_read(msg_fake.msg_iov, msg_iov_fake64, sizeof(struct iovec64_) * msg_fake.msg_iovlen))
        return _EFAULT;
    for (unsigned i = 0; i < msg_fake.msg_iovlen; i++)
        vec[i] = (struct send_vec) {(addr_t) msg_iov_fake64[i].base, msg_iov_fake64[i].len};
#else
    struct iovec_ msg_iov_fake[msg_fake.msg_iovlen ? msg_fake.msg_iovlen : 1];
    if (msg_fake.msg_iovlen && user_read(msg_fake.msg_iov, msg_iov_fake, sizeof(struct iovec_) * msg_fake.msg_iovlen))
        return _EFAULT;
    for (unsigned i = 0; i < msg_fake.msg_iovlen; i++)
        vec[i] = (struct send_vec) {msg_iov_fake[i].base, msg_iov_fake[i].len};
#endif
    size_t total = send_vec_total(vec, msg_fake.msg_iovlen);
    bool message = sock_is_message_socket(sock);
    if (message && total > SEND_MESSAGE_MAX_)
        return _EMSGSIZE;
    size_t chunk = total < SEND_CHUNK_ ? total : SEND_CHUNK_;
    unsigned vec_i = 0;
    uint64_t vec_in = 0;
    bool faulted;
    char *send_buf = malloc(chunk ? chunk : 1);
    if (send_buf == NULL)
        return _ENOMEM;
    struct iovec msg_iov[1];
    msg_iov[0].iov_base = send_buf;
    msg_iov[0].iov_len = send_gather(vec, msg_fake.msg_iovlen, &vec_i, &vec_in, send_buf, chunk, &faulted);
    msg.msg_iov = msg_iov;
    msg.msg_iovlen = 1;
    if (faulted && (message || msg_iov[0].iov_len == 0)) {
        err = _EFAULT;
        goto out_free_iov;
    }

    // msg_control
    uint8_t msg_control_buf[2048];
    uint8_t *msg_control = NULL;
    if (msg_fake.msg_control != 0) {
        if (msg_fake.msg_controllen > sizeof(msg_control_buf)) {
            err = _EINVAL;
            goto out_free_iov;
        }
        msg_control = msg_control_buf;
        err = _EFAULT;
        if (user_read(msg_fake.msg_control, msg_control, msg_fake.msg_controllen))
            goto out_free_iov;
    }
    msg.msg_control = NULL;
    msg.msg_controllen = 0;

    struct scm *scm = NULL;
    bool scm_published = false;
    uint64_t scm_id = 0;
    int scm_in_flight_fd = -1;
    unsigned num_fds = 0;
    struct ucred_ cred;
    bool with_cred = false;
    char real_msg_control[CMSG_SPACE(sizeof(int))]; // only used if actually sending an fd
    if (sock->socket.domain == AF_LOCAL_ && msg_control != NULL && msg_fake.msg_controllen >= sizeof(struct cmsghdr_guest)) {
        // figure out how many file descriptors we're sending
        uint8_t *mhdr_end = msg_control + msg_fake.msg_controllen;
        struct cmsghdr_guest *cmsg;
        for (cmsg = (void *) msg_control; cmsg != NULL; cmsg = CMSG_NXTHDR_GUEST(cmsg, mhdr_end)) {
            size_t remaining = (size_t)(mhdr_end - (uint8_t *)cmsg);
            if (cmsg->len < sizeof(struct cmsghdr_guest) || cmsg->len > remaining) {
                err = _EINVAL;
                goto out_free_iov;
            }
            if (cmsg->level != SOL_SOCKET_)
                continue;
            // Who the sender says it is, which only root may make up.
            if (cmsg->type == SCM_CREDENTIALS_) {
                err = _EINVAL;
                if (cmsg->len != sizeof(struct cmsghdr_guest) + sizeof(struct ucred_))
                    goto out_free_iov;
                memcpy(&cred, cmsg->data, sizeof(cred));
                err = _EPERM;
                if (!superuser() && (cred.pid != current->tgid ||
                        (cred.uid != current->uid && cred.uid != current->euid && cred.uid != current->suid) ||
                        (cred.gid != current->gid && cred.gid != current->egid && cred.gid != current->sgid)))
                    goto out_free_iov;
                with_cred = true;
                continue;
            }
            if (cmsg->type != SCM_RIGHTS_) {
                err = _EINVAL;
                goto out_free_iov;
            }
            num_fds += (cmsg->len - sizeof(struct cmsghdr_guest)) / sizeof(fd_t);
        }
        if (num_fds > 253) { // SCM_MAX_FD
            err = _EINVAL;
            goto out_free_iov;
        }

        if (num_fds > 0) {
            scm_sweep();
            scm = scm_new(num_fds);
            if (scm == NULL) {
                err = _ENOMEM;
                goto out_free_iov;
            }
            unsigned fd_i = 0;
            for (cmsg = (void *) msg_control; cmsg != NULL; cmsg = CMSG_NXTHDR_GUEST(cmsg, mhdr_end)) {
                if (cmsg->level != SOL_SOCKET_ || cmsg->type != SCM_RIGHTS_)
                    continue;
                fd_t *fds = (void *) cmsg->data;
                for (unsigned i = 0; i < (cmsg->len - sizeof(struct cmsghdr_guest)) / sizeof(fd_t); i++) {
                    STRACE(" sending fd %d", fds[i]);
                    // retained under the table lock: a close in another
                    // thread cannot free it before the message holds it
                    struct fd *send_fd = f_get_retained(fds[i]);
                    if (send_fd == NULL) {
                        err = _EBADF;
                        goto out_free_scm;
                    }
                    scm->fds[fd_i++] = send_fd;
                    scm->num_fds = fd_i;
                }
            }
        }
    }
    if (sock->socket.domain == AF_LOCAL_ && scm == NULL && (with_cred || scm_wants_creds(sock))) {
        scm_sweep();
        scm = scm_new(0);
    }
    if (scm != NULL) {
        if (with_cred)
            scm->cred = cred;
        err = scm_attach(sock, scm, &msg, real_msg_control, &scm_in_flight_fd);
        // Credentials alone are left out rather than fail the message.
        if (err < 0 && num_fds > 0)
            goto out_free_scm;
        if (err < 0) {
            scm_free(scm);
            scm = NULL;
        } else {
            scm_published = true;
            scm_id = scm->id;
        }
    }

    msg.msg_flags = sock_flags_to_real(msg_fake.msg_flags);
    err = _EINVAL;
    if (msg.msg_flags < 0)
        goto out_free_scm;
    int real_flags = sock_flags_to_real(flags);
    if (real_flags < 0)
        goto out_free_scm;

    ssize_t sent = host_sendmsg(sock, &msg, real_flags, flags);
    if (sent < 0) {
        if (errno == ENOENT && sock->socket.domain == AF_LOCAL_)
            errno = ECONNREFUSED;
        err = sock_send_errno(sock, flags);
        goto out_free_scm;
    }
    // A receiver may have freed the entry by now.
    if (scm_published)
        scm_sent(scm_id, scm_in_flight_fd);
    scm = NULL;
    // A stream goes on chunk after chunk; the control data went with the
    // first.
    size_t done = (size_t) sent;
    size_t got = msg_iov[0].iov_len;
    while (!message && !faulted && done == got && done < total) {
        size_t next = send_gather(vec, msg_fake.msg_iovlen, &vec_i, &vec_in, send_buf, chunk, &faulted);
        if (next == 0)
            break;
        ssize_t res = host_send(sock, send_buf, next, real_flags, flags, NULL, 0);
        if (res < 0)
            break;
        done += (size_t) res;
        got += next;
    }
    err = (int) done;
    goto out_free_iov;

out_free_scm:
    if (scm_published)
        scm_not_sent(scm, scm_in_flight_fd);
    else if (scm != NULL)
        scm_free(scm);
out_free_iov:
    free(send_buf);
    return err;
}

int_t sys_recvmsg(fd_t sock_fd, addr_t msghdr_addr, int_t flags) {
    STRACE("recvmsg(%d, %#x, %d)", sock_fd, msghdr_addr, flags);
    struct fd *sock FD_REF = sock_getfd(sock_fd);
    if (sock == NULL)
        return sock_missing(sock_fd);
    if (sock_revoked(sock))
        return _ENETDOWN;

    if (fd_is_netlink_stub(sock))
        return netlink_stub_recvmsg(sock, msghdr_addr, flags);

    // Read the guest msghdr struct into our internal 32-bit representation
    struct msghdr_ msg_fake;
#ifdef GUEST_ARM64
    struct msghdr64_ msg_fake64;
    if (user_get(msghdr_addr, msg_fake64))
        return _EFAULT;
    msg_fake.msg_name = (addr_t)msg_fake64.msg_name;
    msg_fake.msg_namelen = msg_fake64.msg_namelen;
    msg_fake.msg_iov = (addr_t)msg_fake64.msg_iov;
    msg_fake.msg_iovlen = (uint_t)msg_fake64.msg_iovlen;
    msg_fake.msg_control = (addr_t)msg_fake64.msg_control;
    msg_fake.msg_controllen = (uint_t)msg_fake64.msg_controllen;
    msg_fake.msg_flags = msg_fake64.msg_flags;
#else
    if (user_get(msghdr_addr, msg_fake))
        return _EFAULT;
#endif
    if ((int_t) msg_fake.msg_namelen < 0)
        return _EINVAL;
    if (msg_fake.msg_iovlen > 1024)
        return _EMSGSIZE;
    if (msg_fake.msg_iovlen != 0 && msg_fake.msg_iov == 0)
        return _EFAULT;
#ifndef MSG_ERRQUEUE
    if (flags & MSG_ERRQUEUE_)
        return _EAGAIN;
#endif

    struct msghdr msg;

    // msg_name
    struct sockaddr_max_ msg_name;
    uint_t msg_name_buffer_len = msg_fake.msg_namelen;
    if (msg_fake.msg_name != 0) {
        msg.msg_name = &msg_name;
        msg.msg_namelen = sizeof(msg_name);
    } else {
        msg.msg_name = NULL;
        msg.msg_namelen = 0;
    }

    // Room for the host descriptors that name passed guest descriptors (one
    // per message, a few in case the host joins messages), also when the
    // guest gave none: then they are taken and released here, as Linux
    // releases descriptors that do not fit, instead of being lost.
    char real_msg_control[CMSG_SPACE(sizeof(int) * 8)] = {};
    if (msg_fake.msg_controllen != 0 || sock->socket.domain == AF_LOCAL_) {
        msg.msg_control = real_msg_control;
        msg.msg_controllen = sizeof(real_msg_control);
    } else {
        msg.msg_control = NULL;
        msg.msg_controllen = 0;
    }

    // MSG_CMSG_CLOEXEC is applied here, to the descriptors installed.
    bool cmsg_cloexec = (flags & MSG_CMSG_CLOEXEC_) != 0;
    flags &= ~MSG_CMSG_CLOEXEC_;
    int real_flags = sock_flags_to_real(flags);
    if (real_flags < 0)
        return _EINVAL;

    // msg_iovec (no initial content)
#ifdef GUEST_ARM64
    size_t iov_room = msg_fake.msg_iovlen != 0 ? msg_fake.msg_iovlen : 1; // no array is empty
    struct iovec64_ msg_iov_fake64[iov_room];
    if (user_read(msg_fake.msg_iov, msg_iov_fake64, msg_fake.msg_iovlen * sizeof(msg_iov_fake64[0])))
        return _EFAULT;
    for (size_t i = 0; i < msg_fake.msg_iovlen; i++)
        if ((int64_t) msg_iov_fake64[i].len < 0)
            return _EINVAL;
    struct iovec msg_iov[iov_room];
    msg.msg_iov = msg_iov;
    msg.msg_iovlen = msg_fake.msg_iovlen;
    addr_t msg_iov_bases[iov_room]; // save guest base addrs for writeback
    // No more than Linux gives at once, nor than a socket of the host holds
    // when what is there will do.
    size_t iov_left = flags & MSG_WAITALL_ ? 0x7ffff000 : 16 << 20;
    for (size_t i = 0; i < (size_t) msg.msg_iovlen; i++) {
        msg_iov_bases[i] = (addr_t)msg_iov_fake64[i].base;
        msg_iov[i].iov_len = msg_iov_fake64[i].len < iov_left ? (size_t) msg_iov_fake64[i].len : iov_left;
        iov_left -= msg_iov[i].iov_len;
        msg_iov[i].iov_base = malloc(msg_iov[i].iov_len);
        if (msg_iov[i].iov_len != 0 && msg_iov[i].iov_base == NULL) {
            for (size_t j = 0; j < i; j++)
                free(msg_iov[j].iov_base);
            return _ENOMEM;
        }
    }
#else
    struct iovec_ msg_iov_fake[msg_fake.msg_iovlen];
    if (user_get(msg_fake.msg_iov, msg_iov_fake))
        return _EFAULT;
    struct iovec msg_iov[msg_fake.msg_iovlen];
    msg.msg_iov = msg_iov;
    msg.msg_iovlen = sizeof(msg_iov) / sizeof(msg_iov[0]);
    for (size_t i = 0; i < (size_t) msg.msg_iovlen; i++) {
        msg_iov[i].iov_len = msg_iov_fake[i].len;
        msg_iov[i].iov_base = malloc(msg_iov_fake[i].len);
        if (msg_iov[i].iov_len != 0 && msg_iov[i].iov_base == NULL) {
            for (size_t j = 0; j < i; j++)
                free(msg_iov[j].iov_base);
            return _ENOMEM;
        }
    }
#endif

    // Same iOS-safe wait pattern as sys_recvfrom: avoid unbounded blocking
    // in host recvmsg() so guest signals can always be delivered. But only
    // wait when the caller actually wants blocking behavior — if the fd is
    // nonblock (SOCK_NONBLOCK set by guest or via fcntl), surface EAGAIN
    // immediately instead of waiting. This is critical for musl's
    // res_msend, which creates nonblock sockets and calls
    // recvmsg(fd, &mh, 0) — it relies on EAGAIN on empty buffer to end its
    // "drain pending responses" loop. Same bug that used to affect
    // sys_recvfrom before 76907b86.
    int host_flags_rm = fcntl(sock->real_fd, F_GETFL, 0);
    bool host_nonblock_rm = (host_flags_rm >= 0) && (host_flags_rm & O_NONBLOCK);
    bool guest_nonblock_rm = (sock->flags & O_NONBLOCK_) != 0;
    bool should_wait_rm = !(real_flags & MSG_DONTWAIT) && !guest_nonblock_rm && !host_nonblock_rm &&
        !(flags & MSG_ERRQUEUE_);

    ssize_t res = -1;
    int err = 0;
    if (should_wait_rm) {
        for (;;) {
            res = host_recvmsg(sock, &msg, real_flags | MSG_DONTWAIT);
            if (res >= 0)
                break;
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                err = errno_map();
                break;
            }
            if (sock_read_shut(sock)) {
                res = 0;
                msg.msg_namelen = 0;
                msg.msg_controllen = 0;
                msg.msg_flags = 0;
                break;
            }
            int wr = sock_wait_readable(sock);
            if (wr < 0) {
                err = wr;
                break;
            }
        }
    } else {
        res = host_recvmsg(sock, &msg, real_flags);
        if (res < 0)
            err = errno_map();
    }
#ifdef __APPLE__
    if (res > 0 && sock->socket.domain == AF_LOCAL_ && sock->socket.type == SOCK_STREAM_ && !(flags & MSG_PEEK_))
        res = receive_to_descriptors(sock, &msg, real_msg_control, sizeof(real_msg_control), res);
#endif
    // The rest, for a caller who wants all of it.
    if (should_wait_rm && res > 0 && sock_waits_for_all(sock, flags)) {
        size_t skip = (size_t) res;
        for (size_t i = 0; i < (size_t) msg.msg_iovlen; i++) {
            while (skip < msg_iov[i].iov_len) {
                ssize_t more = recv(sock->real_fd, (char *) msg_iov[i].iov_base + skip,
                        msg_iov[i].iov_len - skip, MSG_DONTWAIT);
                if (more > 0) {
                    skip += (size_t) more;
                    res += more;
                } else if (more == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) ||
                        (errno != EINTR && sock_wait_readable(sock) < 0)) {
                    goto received;
                }
            }
            skip -= msg_iov[i].iov_len;
        }
    received:;
    }
    // The shutdown that cut the socket off ended the wait (end of file).
    if (res == 0 && sock_revoked(sock)) {
        res = -1;
        err = _ENETDOWN;
    }
    if (res == 0 && msg.msg_iovlen != 0 && msg_iov[0].iov_len != 0 && sock_take_reset(sock)) {
        res = -1;
        err = _ECONNRESET;
    }
    // don't return err quite yet, there are outstanding mallocs

    // msg_iovec (changed)
    // copy as many bytes as were received, according to the return value
    size_t n = res;
    if (res < 0 || receive_discards(sock, flags))
        n = 0;
    for (size_t i = 0; i < (size_t) msg.msg_iovlen; i++) {
        size_t chunk_size = msg_iov[i].iov_len;
        if (chunk_size > n)
            chunk_size = n;
        if (chunk_size > 0) {
#ifdef GUEST_ARM64
            if (user_write(msg_iov_bases[i], msg_iov[i].iov_base, chunk_size))
#else
            if (user_write(msg_iov_fake[i].base, msg_iov[i].iov_base, chunk_size))
#endif
            {
                err = _EFAULT;
                n = chunk_size;
            }
        }
        n -= chunk_size;
        free(msg_iov[i].iov_base);
    }
    // After a fault the descriptors that came are still to be released, or
    // each such call would cost the app one of its own for good.

    // msg_control (changed): the guest descriptors named by the host
    // descriptors received, as many as fit; the rest are released and
    // MSG_CTRUNC is set, as on Linux.
    uint_t msg_control_buffer_len = msg_fake.msg_controllen;
    msg_fake.msg_controllen = 0;
    bool ctrunc = false;
    size_t control_used = 0;
    struct ucred_ from = {.pid = 0, .uid = 65534, .gid = 65534};
    bool from_known = false;
    if (res >= 0 && msg.msg_control != NULL) {
        bool peek = (real_flags & MSG_PEEK) != 0;
        struct fd *passed[253 * 8];
        unsigned passed_count = 0;
        for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg); cmsg != NULL; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS)
                continue;
            // Of a message that was cut, no more than what came.
            size_t came = (size_t) ((char *) msg.msg_control + msg.msg_controllen - (char *) CMSG_DATA(cmsg));
            size_t count = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            if (count > came / sizeof(int))
                count = came / sizeof(int);
            for (size_t i = 0; i < count; i++) {
                int host_fd;
                memcpy(&host_fd, CMSG_DATA(cmsg) + i * sizeof(int), sizeof(int));
                struct scm *scm = sock->socket.domain == AF_LOCAL_ ? scm_claim(host_fd, peek) : NULL;
                close(host_fd);
                if (scm == NULL)
                    continue;
                from = scm->cred;
                from_known = true;
                for (unsigned j = 0; j < scm->num_fds; j++) {
                    if (passed_count < sizeof(passed) / sizeof(passed[0]))
                        passed[passed_count++] = scm->fds[j];
                    else
                        fd_close(scm->fds[j]);
                    scm->fds[j] = NULL;
                }
                scm_free(scm);
            }
        }
        if (msg.msg_flags & MSG_CTRUNC)
            ctrunc = true;
        msg.msg_flags &= ~MSG_CTRUNC;
        size_t header = sizeof(struct cmsghdr_guest);
        // Who sent it, before what was sent. Of a message that does not say
        // so, sent before this socket asked, the other end is known.
        if (sock_passcred(sock)) {
            if (!from_known) {
                lock(&peer_lock);
                if (sock->socket.unix_peer != NULL)
                    from = sock->socket.unix_peer->socket.unix_cred;
                unlock(&peer_lock);
            }
            uint8_t cred_control[sizeof(struct cmsghdr_guest) + sizeof(struct ucred_)] __attribute__((aligned(8)));
            struct cmsghdr_guest *guest_cmsg = (void *) cred_control;
            guest_cmsg->len = sizeof(cred_control);
            guest_cmsg->level = SOL_SOCKET_;
            guest_cmsg->type = SCM_CREDENTIALS_;
            memcpy(guest_cmsg->data, &from, sizeof(from));
            if (msg_fake.msg_control == 0 || msg_control_buffer_len < sizeof(cred_control)) {
                ctrunc = true;
            } else if (user_write(msg_fake.msg_control, cred_control, sizeof(cred_control))) {
                for (unsigned i = 0; i < passed_count; i++)
                    fd_close(passed[i]);
                return _EFAULT;
            } else {
                control_used = (sizeof(cred_control) + sizeof(addr_t) - 1) & ~(sizeof(addr_t) - 1);
                if (control_used > msg_control_buffer_len)
                    control_used = msg_control_buffer_len;
                msg_fake.msg_controllen = control_used;
            }
        }
        if (passed_count > 0) {
            size_t control_left = msg_control_buffer_len - control_used;
            unsigned room = msg_fake.msg_control != 0 && control_left >= header ?
                (unsigned) ((control_left - header) / sizeof(fd_t)) : 0;
            unsigned installed = 0;
            uint8_t guest_control[sizeof(struct cmsghdr_guest) + sizeof(passed) / sizeof(passed[0]) * sizeof(fd_t)];
            struct cmsghdr_guest *guest_cmsg = (void *) guest_control;
            fd_t *fds = (void *) guest_cmsg->data;
            for (unsigned i = 0; i < passed_count; i++) {
                if (installed < room && err >= 0) {
                    fd_t f = f_install(passed[i], cmsg_cloexec ? O_CLOEXEC_ : 0); // releases it on failure
                    if (f >= 0) {
                        STRACE(" receiving fd %d", f);
                        fds[installed++] = f;
                        continue;
                    }
                    ctrunc = true;
                    continue;
                }
                fd_close(passed[i]);
                ctrunc = true;
            }
            if (installed > 0) {
                guest_cmsg->len = header + installed * sizeof(fd_t);
                guest_cmsg->level = SOL_SOCKET_;
                guest_cmsg->type = SCM_RIGHTS_;
                if (user_write(msg_fake.msg_control + control_used, guest_cmsg, guest_cmsg->len)) {
                    for (unsigned i = 0; i < installed; i++)
                        sys_close(fds[i]);
                    return _EFAULT;
                }
                // The space used, padding included, as Linux reports it.
                size_t used = (guest_cmsg->len + sizeof(addr_t) - 1) & ~(sizeof(addr_t) - 1);
                msg_fake.msg_controllen = control_used + (used < control_left ? used : control_left);
            }
        }
    }

    // by now the iovecs and scm have been freed so we can return
    if (err < 0)
        return err;

    // msg_name (changed)
    if (msg.msg_name != 0) {
        int err = sockaddr_write_sender(sock, res, msg_fake.msg_name, msg.msg_name, msg_name_buffer_len, &msg.msg_namelen);
        if (err < 0)
            return err;
    }
    msg_fake.msg_namelen = msg.msg_namelen;

    // msg_flags (changed)
    msg_fake.msg_flags = sock_flags_from_real(msg.msg_flags) | (ctrunc ? MSG_CTRUNC_ : 0);

    // Write back the updated msghdr to guest memory
#ifdef GUEST_ARM64
    msg_fake64.msg_namelen = msg_fake.msg_namelen;
    msg_fake64.msg_controllen = msg_fake.msg_controllen;
    msg_fake64.msg_flags = msg_fake.msg_flags;
    if (user_put(msghdr_addr, msg_fake64))
        return _EFAULT;
#else
    if (user_put(msghdr_addr, msg_fake))
        return _EFAULT;
#endif
    return res;
}

struct mmsghdr_ {
    struct msghdr_ hdr;
    uint_t len;
};

#ifdef GUEST_ARM64
struct mmsghdr64_ {
    struct msghdr64_ hdr;
    uint32_t len;
    uint32_t _pad;
};
#endif

static int sock_check(fd_t sock_fd) {
    struct fd *sock FD_REF = sock_getfd(sock_fd);
    return sock == NULL ? sock_missing(sock_fd) : 0;
}

int_t sys_recvmmsg(fd_t sock_fd, addr_t msg_vec, uint_t vec_len, int_t flags, addr_t timeout_addr) {
    STRACE("recvmmsg(%d, %#x, %d, %d)", sock_fd, msg_vec, vec_len, flags);
    // Looked at after each message: Linux does not wait less for it.
    struct timespec deadline = {0};
    if (timeout_addr != 0) {
        struct timespec_ timeout;
        if (user_get(timeout_addr, timeout))
            return _EFAULT;
        if ((sqword_t) timeout.sec < 0 || timeout.nsec >= 1000000000)
            return _EINVAL;
        clock_gettime(CLOCK_MONOTONIC, &deadline);
        deadline = timespec_add_capped(deadline, convert_timespec(timeout));
    }
    int err = sock_check(sock_fd);
    if (err < 0)
        return err;
    if (vec_len > 1024)
        vec_len = 1024;
    bool wait_for_one = (flags & MSG_WAITFORONE_) != 0;
    flags &= ~MSG_WAITFORONE_;
    int num_recv = 0;
#ifdef GUEST_ARM64
    size_t mmsghdr_size = sizeof(struct mmsghdr64_);
    size_t len_offset = offsetof(struct mmsghdr64_, len);
#else
    size_t mmsghdr_size = sizeof(struct mmsghdr_);
    size_t len_offset = offsetof(struct mmsghdr_, len);
#endif
    for (unsigned i = 0; i < vec_len; i++) {
        addr_t msghdr = msg_vec + i * mmsghdr_size;
        int_t res = sys_recvmsg(sock_fd, msghdr, flags);
        if (res >= 0) {
            addr_t msg_len_addr = msghdr + len_offset;
            if (user_put(msg_len_addr, res))
                res = _EFAULT;
        }
        if (res < 0) {
            if (num_recv > 0)
                break;
            return res;
        }
        num_recv++;
        if (wait_for_one)
            flags |= MSG_DONTWAIT_;
        if (timeout_addr != 0) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            struct timespec left = timespec_subtract(deadline, now);
            if (!timespec_positive(left))
                left = (struct timespec) {0};
            struct timespec_ timeout = {.sec = left.tv_sec, .nsec = left.tv_nsec};
            if (user_put(timeout_addr, timeout))
                return _EFAULT;
            if (!timespec_positive(left))
                break;
        }
    }
    return num_recv;
}

int_t sys_sendmmsg(fd_t sock_fd, addr_t msg_vec, uint_t vec_len, int_t flags) {
    int num_sent = 0;
    int err = sock_check(sock_fd);
    if (err < 0)
        return err;
    if (vec_len > 1024)
        vec_len = 1024;
#ifdef GUEST_ARM64
    size_t mmsghdr_size = sizeof(struct mmsghdr64_);
    size_t len_offset = offsetof(struct mmsghdr64_, len);
#else
    size_t mmsghdr_size = sizeof(struct mmsghdr_);
    size_t len_offset = offsetof(struct mmsghdr_, len);
#endif
    for (unsigned i = 0; i < vec_len; i++) {
        addr_t msghdr = msg_vec + i * mmsghdr_size;
        int_t res = sys_sendmsg(sock_fd, msghdr, flags);
        if (res >= 0) {
            addr_t msg_len_addr = msghdr + len_offset;
            if (user_put(msg_len_addr, res))
                res = _EFAULT;
        }
        if (res < 0) {
            // From the man page:
            // If an error occurs after at least one message has been sent, the
            // call succeeds, and returns the number of messages sent.  The
            // error code is lost.
            if (num_sent > 0)
                break;
            return res;
        }
        num_sent++;
    }
    return num_sent;
}

static void sock_translate_err(struct fd *fd, int *err) {
    // on ios, when the device goes to sleep, all connected sockets are killed.
    // reads/writes return ENOTCONN, which I'm pretty sure is a violation of
    // posix. so instead, detect this and return ECONNRESET.
    if (*err == _ENOTCONN) {
        struct sockaddr addr;
        socklen_t len = sizeof(addr);
        if (getpeername(fd->real_fd, &addr, &len) < 0 && errno == EINVAL) {
            *err = _ECONNRESET;
        }
    }
}

// sock_read / sock_write: behave exactly like realfs_read / realfs_write
// (a single host read/write call, with no poll and no flag change), except
// that EINTR is handled specially: if there is a guest signal pending, we
// surface EINTR back to the guest instead of blindly retrying.
//
// The original realfs_read/realfs_write does `while (errno == EINTR) retry`,
// which swallows the SIGUSR1 wake iSH uses to deliver guest signals into
// blocked host syscalls. Combined with iOS occasionally deferring signal
// delivery (thread suspension on backgrounding), this causes indefinite
// hangs on any blocking socket read/write (git HTTPS, nc, telnet, etc.).
//
// We intentionally do NOT poll, do NOT mess with nonblock flags, and do NOT
// switch to recv/send. This minimizes regression risk — the host I/O path
// is byte-for-byte identical to the original implementation for every case
// except "host syscall got EINTR AND guest has a pending signal", which is
// precisely the bug we need to fix.
static ssize_t sock_read(struct fd *fd, void *buf, size_t size) {
    if (fd_is_netlink_stub(fd)) return netlink_receive(fd, buf, size, 0);
    if (sock_revoked(fd))
        return _ENETDOWN;
    if (size == 0)
        return 0;
    int err;
    int eintr_count = 0;
    for (;;) {
        ssize_t res = host_recvfrom(fd, buf, size, MSG_DONTWAIT, NULL, NULL);
        if (res >= 0) { err = (int)res; break; }
        if ((errno == EAGAIN || errno == EWOULDBLOCK) && sock_host_waits(fd)) {
            if (sock_read_shut(fd)) {
                err = 0;
                break;
            }
            errno = sock_host_wait(fd, false, false, SO_RCVTIMEO);
            if (errno == 0 && sock_revoked(fd))
                return _ENETDOWN;
            if (errno == 0)
                continue;
        }
        if (errno != EINTR) { err = errno_map(); break; }
        eintr_count++;
        // EINTR: only surface to guest if there is actually a pending signal
        // that the guest wants to handle. Otherwise retry (matches the
        // original realfs_read behavior for spurious EINTR).
        if (current->sighand != NULL) {
            lock(&current->sighand->lock);
            bool pending = task_signal_pending(current);
            unlock(&current->sighand->lock);
            if (pending) { err = _EINTR; break; }
        }
        // no guest signal — retry the host read
    }
    if (eintr_count >= 3) {
        printk("NETDIAG sock_read-eintr(pid=%d comm=%.16s fd=%d) count=%d err=%d\n",
               current->pid, current->comm, fd->real_fd, eintr_count, err);
    }
    // Woken by the shutdown that cut the socket off (end of file).
    if (err == 0 && size != 0 && sock_revoked(fd))
        return _ENETDOWN;
    if (err == 0 && size != 0 && sock_take_reset(fd))
        return _ECONNRESET;
    sock_translate_err(fd, &err);
    return err;
}

static ssize_t sock_write(struct fd *fd, const void *buf, size_t size) {
    if (fd_is_netlink_stub(fd)) return netlink_stub_reply(fd, buf, size);
    if (sock_revoked(fd))
        return _ENETDOWN;
    if (sock_policy_refuses_peer(fd))
        return _EPERM;
    int err;
    int eintr_count = 0;
    for (;;) {
        ssize_t res = host_sendto(fd, buf, size, 0, 0, NULL, 0);
        if (res >= 0) { err = (int)res; break; }
        if (errno == EAGAIN) fd->async_full = true;
        sock_send_unconnected(fd);
        if (errno != EINTR) { err = errno_map(); break; }
        eintr_count++;
        if (sock_wait_over()) { err = _EINTR; break; }
    }
    if (eintr_count >= 3) {
        printk("NETDIAG sock_write-eintr(pid=%d comm=%.16s fd=%d) count=%d err=%d\n",
               current->pid, current->comm, fd->real_fd, eintr_count, err);
    }
    sock_translate_err(fd, &err);
    return err;
}

static int sock_close(struct fd *fd) {
    if (fd_is_netlink_stub(fd)) {
        lock(&netlink_lock);
        list_remove(&fd->socket.netlink_link);
        unlock(&netlink_lock);
        close(fd->socket.netlink_peer_fd);
    }

    sockrestart_end_listen(fd);
    sock_forget_exposed(fd);
    unix_bound_remove(fd);
    inode_release_if_exist(fd->socket.unix_name_inode);
    if (fd->socket.unix_name_abstract != NULL)
        unix_abstract_release(fd->socket.unix_name_abstract);
    // The peer link goes, and messages known to be on this socket are taken
    // off the list, under both locks (the order sendmsg uses), so no message
    // published afterwards can name this socket as its receiver. They are
    // gone with the host socket; the sweep finds the rest by their pipes,
    // which on Darwin relies on poll reporting a pipe without a reader
    // (POLLHUP). One whose host send has not returned is left to its
    // sender, with the receiver forgotten.
    struct list gone;
    list_init(&gone);
    struct scm *scm, *tmp;
    lock(&peer_lock);
    if (sock_is_records(fd) && fd->fs_data != NULL)
        record_close(fd);
    struct fd *peer = fd->socket.unix_peer;
#ifdef __APPLE__
    int unread = 0;
    if (peer != NULL && fd->socket.type == SOCK_STREAM_ && ioctl(fd->real_fd, FIONREAD, &unread) == 0 && unread > 0)
        atomic_store(&peer->socket.peer_reset, true);
#endif
    if (peer != NULL)
        peer->socket.unix_peer = NULL;
    if (fd->socket.unix_connect_token != 0)
        list_remove(&fd->socket.unix_pending);
    if (fd->socket.domain == AF_LOCAL_) {
        lock(&scm_lock);
        list_for_each_entry_safe(&scm_in_flight, scm, tmp, link) {
            if (scm->receiver != fd)
                continue;
            if (scm->sending) {
                scm->receiver = NULL;
                continue;
            }
            scm_unpublish_locked(scm);
            list_add_tail(&gone, &scm->link);
        }
        unlock(&scm_lock);
    }
    unlock(&peer_lock);
    // Nobody finds this socket through its peer any more.
    free(fd->fs_data);
    fd->fs_data = NULL;
    int err = realfs_close(fd);
    if (fd->socket.domain == AF_LOCAL_) {
        list_for_each_entry_safe(&gone, scm, tmp, link) {
            list_remove(&scm->link);
            scm_free(scm);
        }
        scm_sweep();
    }
    return err;
}

// Sockets passed in circles: a socket whose only references are held by
// messages in flight, on sockets that are themselves only in flight, can
// never be received, as Linux's unix_gc finds. Messages on such sockets are
// released, which closes them. Messages whose receiving socket is not known
// (sent by name) keep what they carry. Called by fd_close when a socket's
// last reference outside messages goes.
void sock_scm_collect(void) {
    struct list gone;
    list_init(&gone);
    struct scm *scm, *tmp;
    lock(&scm_lock);
    bool any = false;
    list_for_each_entry(&scm_in_flight, scm, link) {
        struct fd *r = scm->receiver;
        if (r != NULL) {
            r->scm_gc_candidate = atomic_load(&r->refcount) == atomic_load(&r->scm_refs);
            any |= r->scm_gc_candidate;
        }
    }
    if (any) {
        // Whatever a message on a live (or unknown) socket carries is
        // reachable, and so is everything on what it carries.
        bool changed;
        do {
            changed = false;
            list_for_each_entry(&scm_in_flight, scm, link) {
                if (scm->receiver != NULL && scm->receiver->scm_gc_candidate)
                    continue;
                for (unsigned i = 0; i < scm->num_fds; i++) {
                    if (scm->fds[i]->scm_gc_candidate) {
                        scm->fds[i]->scm_gc_candidate = false;
                        changed = true;
                    }
                }
            }
        } while (changed);
        list_for_each_entry_safe(&scm_in_flight, scm, tmp, link) {
            if (scm->receiver != NULL && scm->receiver->scm_gc_candidate && !scm->sending) {
                scm_unpublish_locked(scm);
                list_add_tail(&gone, &scm->link);
            }
        }
    }
    list_for_each_entry(&scm_in_flight, scm, link)
        if (scm->receiver != NULL)
            scm->receiver->scm_gc_candidate = false;
    list_for_each_entry(&gone, scm, link)
        if (scm->receiver != NULL)
            scm->receiver->scm_gc_candidate = false;
    unlock(&scm_lock);
    list_for_each_entry_safe(&gone, scm, tmp, link) {
        list_remove(&scm->link);
        scm_free(scm);
    }
}

#define SIOCATMARK_ 0x8905
#define SIOCOUTQ_ 0x5411

static ssize_t sock_ioctl_size(int cmd) {
    if (cmd == SIOCATMARK_ || cmd == SIOCOUTQ_)
        return sizeof(int_t);
    ssize_t size = netif_ioctl_size(cmd);
    return size >= 0 ? size : realfs_ioctl_size(cmd);
}

static int sock_ioctl(struct fd *fd, int cmd, void *arg) {
    if (netif_ioctl_size(cmd) >= 0)
        return netif_ioctl(cmd, arg);
    if (cmd == SIOCATMARK_) {
        if (sock_revoked(fd) || fd->socket.type != SOCK_STREAM_ || fd->socket.domain == AF_LOCAL_)
            return _ENOTTY;
        int mark = sockatmark(fd->real_fd);
        if (mark < 0)
            return errno_map();
        *(int_t *) arg = mark;
        return 0;
    }
    if (cmd == FIONREAD_ && sock_is_records(fd)) {
        int waiting = record_waiting(fd);
        if (waiting < 0)
            return waiting;
        *(int_t *) arg = waiting;
        return 0;
    }
#ifdef __APPLE__
    // The next datagram, as on Linux. Darwin counts all that are waiting.
    if (cmd == FIONREAD_ && sock_is_message_socket(fd)) {
        *(int_t *) arg = (int_t) datagram_length(fd, MSG_TRUNC);
        return 0;
    }
#endif
    if (cmd == SIOCOUTQ_) {
        int queued = 0;
#if defined(__APPLE__)
        socklen_t len = sizeof(queued);
        if (getsockopt(fd->real_fd, SOL_SOCKET, SO_NWRITE, &queued, &len) < 0)
            return errno_map();
#else
        if (ioctl(fd->real_fd, TIOCOUTQ, &queued) < 0)
            return errno_map();
#endif
        *(int_t *) arg = queued;
        return 0;
    }
    return realfs_ioctl(fd, cmd, arg);
}

const struct fd_ops socket_fdops = {
    .read = sock_read,
    .write = sock_write,
    .close = sock_close,
    .poll = realfs_poll,
    .getflags = realfs_getflags,
    .setflags = realfs_setflags,
    .ioctl_size = sock_ioctl_size,
    .ioctl = sock_ioctl,
};

#if defined(__GNUC__) && __GNUC__ >= 8
#pragma GCC diagnostic ignored "-Wcast-function-type"
#endif
#if defined(__clang__)
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif
static struct socket_call {
    syscall_t func;
    int args;
} socket_calls[] = {
    {NULL},
    {(syscall_t) sys_socket, 3},
    {(syscall_t) sys_bind, 3},
    {(syscall_t) sys_connect, 3},
    {(syscall_t) sys_listen, 2},
    {(syscall_t) sys_accept, 3},
    {(syscall_t) sys_getsockname, 3},
    {(syscall_t) sys_getpeername, 3},
    {(syscall_t) sys_socketpair, 4},
    {(syscall_t) sys_send, 4}, // send
    {(syscall_t) sys_recv, 4}, // recv
    {(syscall_t) sys_sendto, 6},
    {(syscall_t) sys_recvfrom, 6},
    {(syscall_t) sys_shutdown, 2},
    {(syscall_t) sys_setsockopt, 5},
    {(syscall_t) sys_getsockopt, 5},
    {(syscall_t) sys_sendmsg, 3},
    {(syscall_t) sys_recvmsg, 3},
    {NULL}, // accept4
    {NULL}, // recvmmsg
    {(syscall_t) sys_sendmmsg, 4},
};

int_t sys_socketcall(dword_t call_num, addr_t args_addr) {
    STRACE("%d ", call_num);
    if (call_num < 1 || call_num >= sizeof(socket_calls)/sizeof(socket_calls[0]))
        return _EINVAL;
    struct socket_call call = socket_calls[call_num];
    if (call.func == NULL) {
        FIXME("socketcall %d", call_num);
        return _ENOSYS;
    }

    dword_t args[6];
    if (user_read(args_addr, args, sizeof(dword_t) * call.args))
        return _EFAULT;
    return call.func(args[0], args[1], args[2], args[3], args[4], args[5]);
}
