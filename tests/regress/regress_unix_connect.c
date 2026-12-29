// An AF_UNIX stream connect() completes on the listener's backlog, before
// any accept(). iSH made connect() wait, ignoring signals, until accept()
// paired the sockets, so a single-threaded event loop that connects to its
// own listener (or a server that serves one client at a time) deadlocked.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define SOCK_PATH "/tmp/regress_unix_connect.sock"

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static void on_alarm(int sig) {
    (void) sig;
    static const char msg[] = "HUNG\n";
    write(1, msg, sizeof msg - 1);
    _exit(1);
}

static void on_quiet(int sig) { (void) sig; }

static struct sockaddr_un addr = { .sun_family = AF_UNIX, .sun_path = SOCK_PATH };

static int listener(void) {
    unlink(SOCK_PATH);
    int l = socket(AF_UNIX, SOCK_STREAM, 0);
    if (l < 0 || bind(l, (struct sockaddr *) &addr, sizeof addr) != 0 || listen(l, 8) != 0)
        return -1;
    return l;
}

static int roundtrip(int client, int server) {
    char buf[4] = {0};
    if (write(client, "hi", 2) != 2 || read(server, buf, 2) != 2 || memcmp(buf, "hi", 2) != 0)
        return 0;
    if (write(server, "yo", 2) != 2 || read(client, buf, 2) != 2 || memcmp(buf, "yo", 2) != 0)
        return 0;
    return 1;
}

int main(void) {
    signal(SIGALRM, on_alarm);
    signal(SIGPIPE, SIG_IGN);
    alarm(20);

    puts("blocking connect before accept, one thread");
    int l = listener();
    check(l >= 0, "listen");
    int c = socket(AF_UNIX, SOCK_STREAM, 0);
    check(connect(c, (struct sockaddr *) &addr, sizeof addr) == 0, "connect returns before accept");
    check(write(c, "hi", 2) == 2, "write before accept");
    int s = accept(l, NULL, NULL);
    check(s >= 0, "accept");
    char buf[4] = {0};
    check(read(s, buf, 2) == 2 && memcmp(buf, "hi", 2) == 0, "server reads what was written before accept");
    check(write(s, "yo", 2) == 2 && read(c, buf, 2) == 2 && memcmp(buf, "yo", 2) == 0, "and the client reads the reply");
    struct ucred cred;
    socklen_t len = sizeof cred;
    check(getsockopt(s, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 && cred.pid == getpid(),
          "SO_PEERCRED on the accepted socket names this process");
    len = sizeof cred;
    check(getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 && cred.pid == getpid(),
          "SO_PEERCRED on the connected socket names this process");
    close(c);
    close(s);

    puts("non-blocking connects queue several clients, then accept them");
    int cs[3], ok = 1;
    for (int i = 0; i < 3; i++) {
        cs[i] = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
        if (connect(cs[i], (struct sockaddr *) &addr, sizeof addr) != 0)
            ok = 0;
    }
    check(ok, "three non-blocking connects return 0 before any accept");
    ok = 1;
    for (int i = 0; i < 3; i++) {
        int a = accept(l, NULL, NULL);
        int fl = fcntl(cs[i], F_GETFL);
        fcntl(cs[i], F_SETFL, fl & ~O_NONBLOCK);
        if (a < 0 || !roundtrip(cs[i], a))
            ok = 0;
        close(a);
        close(cs[i]);
    }
    check(ok, "each accepted socket talks to its own client, in order");

    puts("a client that closes before accept");
    c = socket(AF_UNIX, SOCK_STREAM, 0);
    check(connect(c, (struct sockaddr *) &addr, sizeof addr) == 0, "connect");
    close(c);
    s = accept(l, NULL, NULL);
    check(s >= 0, "accept still returns the connection");
    check(read(s, buf, sizeof buf) == 0, "and reads end of file");
    close(s);

    puts("the listener's own process keeps going after more connects");
    c = socket(AF_UNIX, SOCK_STREAM, 0);
    check(connect(c, (struct sockaddr *) &addr, sizeof addr) == 0, "connect");
    s = accept(l, NULL, NULL);
    check(s >= 0 && roundtrip(c, s), "round trip");
    close(c);
    close(s);
    close(l);
    unlink(SOCK_PATH);

    puts("asking for the peer before accept() never hangs");
    l = listener();
    c = socket(AF_UNIX, SOCK_STREAM, 0);
    check(connect(c, (struct sockaddr *) &addr, sizeof addr) == 0, "connect");
    len = sizeof cred;
    check(getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0, "SO_PEERCRED before accept answers");
    // Passing a descriptor before accept(): Linux sends it; iSH needs the
    // pairing and waits, but a signal must end that wait.
    struct sigaction quiet = { .sa_handler = on_quiet };
    sigemptyset(&quiet.sa_mask);
    sigaction(SIGALRM, &quiet, NULL);
    alarm(1);
    int pass = 0;
    char one = 'x';
    struct iovec iov = { .iov_base = &one, .iov_len = 1 };
    union { struct cmsghdr h; char buf[CMSG_SPACE(sizeof(int))]; } u;
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1, .msg_control = u.buf, .msg_controllen = sizeof u.buf };
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &pass, sizeof pass);
    ssize_t sent = sendmsg(c, &msg, 0);
    alarm(0);
    signal(SIGALRM, on_alarm);
    alarm(20);
    check(sent == 1 || (sent == -1 && errno == EINTR), "sendmsg with a descriptor before accept: sent, or EINTR on a signal");
    close(c);
    close(l);
    unlink(SOCK_PATH);

    puts("a datagram socket connects without sending anything");
    const char *dpath = "/tmp/regress_unix_connect.dgram";
    unlink(dpath);
    struct sockaddr_un daddr = { .sun_family = AF_UNIX };
    strcpy(daddr.sun_path, dpath);
    int ds = socket(AF_UNIX, SOCK_DGRAM, 0);
    check(ds >= 0 && bind(ds, (struct sockaddr *) &daddr, sizeof daddr) == 0, "bind a datagram socket");
    int dc = socket(AF_UNIX, SOCK_DGRAM, 0);
    check(connect(dc, (struct sockaddr *) &daddr, sizeof daddr) == 0, "connect to it");
    check(send(dc, "hi", 2, 0) == 2, "send 2 bytes");
    char dbuf[16];
    ssize_t got = recv(ds, dbuf, sizeof dbuf, MSG_DONTWAIT);
    check(got == 2 && memcmp(dbuf, "hi", 2) == 0, "the first datagram received is the one sent");
    check(recv(ds, dbuf, sizeof dbuf, MSG_DONTWAIT) == -1 && errno == EAGAIN, "and nothing else is queued");
    close(dc);
    close(ds);
    unlink(dpath);

    printf("unix-connect: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
