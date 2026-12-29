// Calls the kernel hands to its host, where a Darwin host has another answer
// than Linux: folders that shrink while they are read, appends at an offset,
// large datagrams, connections that a signal interrupts, and accepted sockets.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(ok, what) do { if (!(ok)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)

static void on_signal(int sig) {
    (void) sig;
}

static long now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int tcp_listener(struct sockaddr_in *name, int backlog) {
    socklen_t len = sizeof(*name);
    *name = (struct sockaddr_in) {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(bind(fd, (struct sockaddr *) name, len) == 0 && listen(fd, backlog) == 0 &&
            getsockname(fd, (struct sockaddr *) name, &len) == 0, "a listener");
    return fd;
}

struct entry {
    uint64_t ino;
    int64_t off;
    unsigned short reclen;
    unsigned char type;
    char name[];
};

// Removes what each small read of a folder names before the next read, the way
// rm -r does.
static void shrinking_folder(int files, size_t room) {
    char name[64];
    CHECK(mkdir("shrink", 0755) == 0, "a folder");
    for (int i = 0; i < files; i++) {
        snprintf(name, sizeof(name), "shrink/a-file-with-a-name-%05d", i);
        close(open(name, O_CREAT | O_WRONLY, 0644));
    }
    int fd = open("shrink", O_RDONLY | O_DIRECTORY), removed = 0, twice = 0;
    _Alignas(8) char data[2048];
    long n;
    while ((n = syscall(SYS_getdents64, fd, data, room)) > 0) {
        for (long at = 0; at < n;) {
            struct entry *entry = (void *) (data + at);
            at += entry->reclen;
            if (entry->name[0] == '.')
                continue;
            if (unlinkat(fd, entry->name, 0) == 0)
                removed++;
            else
                twice++;
        }
    }
    CHECK(n == 0, "the end of the folder");
    CHECK(removed == files && twice == 0, "every file named once while the folder shrinks");
    if (removed != files || twice)
        printf("  %d of %d removed, %d named again\n", removed, files, twice);
    close(fd);
    CHECK(rmdir("shrink") == 0, "the folder is empty");
}

// telldir, seekdir, and rewinddir of a program.
static void folder_positions(void) {
    char name[64], names[202][32];
    long at[202];
    CHECK(mkdir("seek", 0755) == 0, "a folder");
    for (int i = 0; i < 200; i++) {
        snprintf(name, sizeof(name), "seek/%d", i);
        close(open(name, O_CREAT | O_WRONLY, 0644));
    }
    DIR *dir = opendir("seek");
    int n = 0;
    struct dirent *entry;
    for (;;) {
        long here = telldir(dir);
        if ((entry = readdir(dir)) == NULL || n == 202)
            break;
        at[n] = here;
        snprintf(names[n++], 32, "%.31s", entry->d_name);
    }
    CHECK(n == 202 && entry == NULL, "every entry");
    int wrong = 0;
    for (int i = n - 1; i >= 0; i -= 7) {
        seekdir(dir, at[i]);
        entry = readdir(dir);
        wrong += entry == NULL || strcmp(entry->d_name, names[i]) != 0;
    }
    CHECK(wrong == 0, "seekdir");
    close(open("seek/new", O_CREAT | O_WRONLY, 0644));
    rewinddir(dir);
    bool new = false;
    for (n = 0; (entry = readdir(dir)) != NULL; n++)
        new |= strcmp(entry->d_name, "new") == 0;
    CHECK(n == 203 && new, "rewinddir reads the folder again");
    closedir(dir);
    for (int i = 0; i < 200; i++) {
        snprintf(name, sizeof(name), "seek/%d", i);
        unlink(name);
    }
    unlink("seek/new");
    CHECK(rmdir("seek") == 0, "the folder is empty");
}

// A folder whose path is longer than 1024 bytes, which is all Darwin has.
static void long_path(void) {
    char part[201], top[4096], name[4096];
    memset(part, 'p', 200);
    part[200] = '\0';
    CHECK(getcwd(top, sizeof(top)) != NULL, "getcwd");
    int made = 0;
    while (made < 12 && mkdir(part, 0755) == 0 && chdir(part) == 0)
        made++;
    CHECK(made == 12, "a path of 2400 bytes");
    CHECK(getcwd(name, sizeof(name)) != NULL && strlen(name) == strlen(top) + 12 * 201, "getcwd of it");
    close(open("file", O_CREAT | O_WRONLY, 0644));
    DIR *dir = opendir(".");
    int n = 0;
    struct dirent *entry;
    while (dir != NULL && (entry = readdir(dir)) != NULL)
        n += strcmp(entry->d_name, "file") == 0 || strcmp(entry->d_name, "..") == 0;
    CHECK(n == 2, "read of it");
    if (dir != NULL)
        closedir(dir);
    CHECK(rename("file", "other") == 0 && unlink("other") == 0, "a file in it");
    for (; made > 0; made--)
        CHECK(chdir("..") == 0 && rmdir(part) == 0, "leave it");
    CHECK(getcwd(name, sizeof(name)) != NULL && strcmp(name, top) == 0, "back at the start");

    // A folder that is gone.
    CHECK(mkdir("gone", 0755) == 0, "a folder");
    int fd = open("gone", O_RDONLY | O_DIRECTORY);
    CHECK(rmdir("gone") == 0, "rmdir");
    _Alignas(8) char data[512];
    long got = syscall(SYS_getdents64, fd, data, sizeof(data));
    CHECK(got == 0 || (got == -1 && errno == ENOENT), "read of a folder that is gone");
    CHECK(openat(fd, "file", O_CREAT | O_WRONLY, 0644) == -1 && errno == ENOENT, "nothing is made in it");
    CHECK(mkdir("gone", 0755) == 0 && openat(fd, "file", O_CREAT | O_WRONLY, 0644) == -1 && errno == ENOENT,
            "nor in another one of its name");
    close(fd);
    CHECK(rmdir("gone") == 0, "the other one is empty");
    CHECK(open(".", O_CREAT | O_RDONLY, 0644) == -1 && errno == EISDIR, "O_CREAT on a folder");
}

// Linux appends whatever offset pwrite names, and leaves the position.
static void append_at_offset(void) {
    char data[16];
    int fd = open("append", O_CREAT | O_RDWR | O_APPEND, 0644);
    CHECK(write(fd, "abcdef", 6) == 6 && lseek(fd, 1, SEEK_SET) == 1, "a file for appending");
    CHECK(pwrite(fd, "XY", 2, 0) == 2, "pwrite");
    CHECK(lseek(fd, 0, SEEK_CUR) == 1, "the position stays");
    CHECK(pread(fd, data, sizeof(data), 0) == 8 && memcmp(data, "abcdefXY", 8) == 0, "pwrite appends");
    close(fd);
    unlink("append");
}

static void datagrams(void) {
    static char out[65507], in[65507];
    struct sockaddr_in name = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(name);
    int to = socket(AF_INET, SOCK_DGRAM, 0), from = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(bind(to, (struct sockaddr *) &name, len) == 0 && getsockname(to, (struct sockaddr *) &name, &len) == 0,
            "a datagram socket");
    memset(out, 'd', sizeof(out));
    static const int sizes[] = {9217, 32768, 65507};
    for (int i = 0; i < 3; i++) {
        CHECK(sendto(from, out, sizes[i], 0, (struct sockaddr *) &name, len) == sizes[i], "a large datagram");
        struct pollfd ready = {.fd = to, .events = POLLIN};
        CHECK(poll(&ready, 1, 2000) == 1 && recv(to, in, sizeof(in), 0) == sizes[i], "arrives");
    }

    // MSG_TRUNC: the length of a datagram that does not fit, and no more bytes
    // than there is room for.
    char small[12];
    memset(small, '.', sizeof(small));
    CHECK(sendto(from, out, 1000, 0, (struct sockaddr *) &name, len) == 1000 &&
            sendto(from, out, 700, 0, (struct sockaddr *) &name, len) == 700, "two datagrams");
    int next = 0;
    struct pollfd come = {.fd = to, .events = POLLIN};
    CHECK(poll(&come, 1, 2000) == 1 && ioctl(to, FIONREAD, &next) == 0 && next == 1000, "FIONREAD tells of the next one");
    CHECK(recv(to, small, 4, MSG_PEEK | MSG_TRUNC) == 1000, "the length of the next one");
    CHECK(memcmp(small, "dddd........", 12) == 0, "its first bytes");
    CHECK(recv(to, small, 4, MSG_TRUNC) == 1000, "its length as it is taken");
    struct iovec room = {small, 4};
    struct msghdr message = {.msg_iov = &room, .msg_iovlen = 1};
    CHECK(recvmsg(to, &message, MSG_TRUNC) == 700 && message.msg_flags & MSG_TRUNC, "the other's with recvmsg");
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0 && send(pair[0], out, 300, 0) == 300 &&
            recv(pair[1], small, 4, MSG_PEEK | MSG_TRUNC) == 300 && recv(pair[1], small, 4, 0) == 4,
            "the length of a Unix datagram");
    close(pair[0]);
    close(pair[1]);
    close(to);
    close(from);
}

static void accepted_socket(void) {
    struct sockaddr_in name;
    int listener = tcp_listener(&name, 5), client = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fcntl(listener, F_SETFL, O_NONBLOCK) == 0, "a listener that does not wait");
    CHECK(connect(client, (struct sockaddr *) &name, sizeof(name)) == 0, "a connection");
    struct pollfd ready = {.fd = listener, .events = POLLIN};
    poll(&ready, 1, 2000);
    int served = accept(listener, NULL, NULL);
    CHECK(served >= 0 && !(fcntl(served, F_GETFL) & O_NONBLOCK), "an accepted socket waits");
    close(client);
    close(served);

    // A client that is gone again before the server gets to it.
    client = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(connect(client, (struct sockaddr *) &name, sizeof(name)) == 0, "a connection");
    struct linger reset = {.l_onoff = 1, .l_linger = 0};
    CHECK(setsockopt(client, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)) == 0, "SO_LINGER");
    close(client);
    usleep(100000);
    struct sockaddr_in peer = {0};
    socklen_t len = sizeof(peer);
    served = accept(listener, (struct sockaddr *) &peer, &len);
    CHECK(served >= 0 && len == sizeof(peer) && peer.sin_family == AF_INET, "accept names a client that has gone");
    int on = 1;
    CHECK(setsockopt(served, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on)) == 0, "an option of a reset connection");
    char byte;
    CHECK(read(served, &byte, 1) == -1 && errno == ECONNRESET, "read of a reset connection");
    close(served);
    close(listener);

    struct sockaddr_un at = {.sun_family = AF_UNIX, .sun_path = "socket"};
    listener = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    client = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(bind(listener, (struct sockaddr *) &at, sizeof(at)) == 0 && listen(listener, 5) == 0 &&
            connect(client, (struct sockaddr *) &at, sizeof(at)) == 0, "a connection by name");
    served = accept(listener, NULL, NULL);
    CHECK(served >= 0 && !(fcntl(served, F_GETFL) & O_NONBLOCK), "an accepted unix socket waits");
    close(served);
    close(client);
    close(listener);
    unlink("socket");
}

static void linger_time(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct linger set = {.l_onoff = 1, .l_linger = 7}, got = {0};
    socklen_t len = sizeof(got);
    CHECK(setsockopt(fd, SOL_SOCKET, SO_LINGER, &set, sizeof(set)) == 0 &&
            getsockopt(fd, SOL_SOCKET, SO_LINGER, &got, &len) == 0 && got.l_onoff && got.l_linger == 7, "SO_LINGER");
    close(fd);
}

struct call {
    int fd;
    struct sockaddr_in name;
    int first, first_error, second, second_error;
    atomic_int done;
};

static void *connecting(void *arg) {
    struct call *call = arg;
    call->first = connect(call->fd, (struct sockaddr *) &call->name, sizeof(call->name));
    call->first_error = errno;
    if (call->first < 0) {
        call->second = connect(call->fd, (struct sockaddr *) &call->name, sizeof(call->name));
        call->second_error = errno;
    }
    call->done = 1;
    return NULL;
}

// A listener with a full queue lets a connect wait. A signal whose handler has
// SA_RESTART does not end the call; after one without it, connect called again
// waits for the same connection.
static void interrupted_connect(bool restart) {
    struct sockaddr_in name;
    int listener = tcp_listener(&name, 1), waiting[8];
    for (int i = 0; i < 8; i++) {
        waiting[i] = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
        connect(waiting[i], (struct sockaddr *) &name, sizeof(name));
    }
    usleep(100000);
    struct sigaction action = {.sa_handler = on_signal, .sa_flags = restart ? SA_RESTART : 0};
    sigaction(SIGUSR1, &action, NULL);
    struct call call = {.fd = socket(AF_INET, SOCK_STREAM, 0), .name = name};
    pthread_t thread;
    pthread_create(&thread, NULL, connecting, &call);
    usleep(200000);
    CHECK(!call.done, "connect waits for room in the queue");
    pthread_kill(thread, SIGUSR1);
    usleep(100000);
    fcntl(listener, F_SETFL, O_NONBLOCK);
    for (long end = now_ms() + 15000; !call.done && now_ms() < end; usleep(10000)) {
        int served = accept(listener, NULL, NULL);
        if (served >= 0)
            close(served);
    }
    CHECK(call.done, "connect ends");
    if (!call.done)
        _exit(1);
    pthread_join(thread, NULL);
    if (restart) {
        CHECK(call.first == 0, "connect goes on after a handler with SA_RESTART");
    } else {
        CHECK(call.first == -1 && call.first_error == EINTR, "connect is interrupted");
        CHECK(call.second == 0, "connect called again waits for the connection");
    }
    if (call.first != 0 && (restart || call.second != 0))
        printf("  first %d (errno %d), second %d (errno %d)\n", call.first, call.first_error, call.second,
                call.second_error);
    for (int i = 0; i < 8; i++)
        close(waiting[i]);
    close(call.fd);
    close(listener);
}

// A Unix socket whose connection is over is not connected again.
static void connected_once(void) {
    struct sockaddr_un first = {.sun_family = AF_UNIX, .sun_path = "first"};
    struct sockaddr_un other = {.sun_family = AF_UNIX, .sun_path = "other"};
    int one = socket(AF_UNIX, SOCK_STREAM, 0), two = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(bind(one, (struct sockaddr *) &first, sizeof(first)) == 0 && listen(one, 5) == 0 &&
            bind(two, (struct sockaddr *) &other, sizeof(other)) == 0 && listen(two, 5) == 0, "two listeners");
    int client = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(connect(client, (struct sockaddr *) &first, sizeof(first)) == 0, "a connection never accepted");
    close(one);
    CHECK(connect(client, (struct sockaddr *) &other, sizeof(other)) == -1 && errno == EISCONN,
            "connect after the listener is gone");
    close(client);
    client = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(connect(client, (struct sockaddr *) &other, sizeof(other)) == 0, "another connection");
    close(accept(two, NULL, NULL));
    CHECK(connect(client, (struct sockaddr *) &other, sizeof(other)) == -1 && errno == EISCONN,
            "connect after the peer is gone");
    close(client);
    close(two);
    unlink("first");
    unlink("other");

    // A TCP socket that was refused may try again.
    struct sockaddr_in name, nobody;
    int listener = tcp_listener(&name, 5);
    close(tcp_listener(&nobody, 1));
    client = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(connect(client, (struct sockaddr *) &nobody, sizeof(nobody)) == -1 && errno == ECONNREFUSED, "a refusal");
    CHECK(connect(client, (struct sockaddr *) &name, sizeof(name)) == 0, "connect after a refusal");
    close(client);
    client = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int on = 1, kept = 0;
    socklen_t len = sizeof(kept);
    setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
    if (connect(client, (struct sockaddr *) &nobody, sizeof(nobody)) == -1 && errno == EINPROGRESS) {
        struct pollfd over = {.fd = client, .events = POLLOUT};
        CHECK(poll(&over, 1, 2000) == 1 && over.revents & POLLERR, "a refusal without waiting");
        CHECK(connect(client, (struct sockaddr *) &nobody, sizeof(nobody)) == -1 && errno == ECONNREFUSED,
                "connect tells of it");
    }
    fcntl(client, F_SETFL, 0);
    CHECK(connect(client, (struct sockaddr *) &name, sizeof(name)) == 0, "connect after it");
    CHECK(getsockopt(client, IPPROTO_TCP, TCP_NODELAY, &kept, &len) == 0 && kept != 0, "an option set before");
    CHECK(write(client, "x", 1) == 1, "the new connection");
    close(client);
    client = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int started = connect(client, (struct sockaddr *) &name, sizeof(name));
    CHECK(started == 0 || errno == EINPROGRESS, "connect without waiting");
    struct pollfd ready = {.fd = client, .events = POLLOUT};
    CHECK(poll(&ready, 1, 2000) == 1, "it is made");
    if (started != 0)
        CHECK(connect(client, (struct sockaddr *) &name, sizeof(name)) == 0, "connect says so once");
    CHECK(connect(client, (struct sockaddr *) &name, sizeof(name)) == -1 && errno == EISCONN, "and only once");
    close(client);
    close(listener);
}

// On TCP, MSG_TRUNC throws the bytes away and leaves the buffer as it is. Never
// is more written than there is room for, whichever call it is.
static void cut_receives(void) {
    char out[5000], in[64];
    memset(out, 'x', sizeof(out));
    struct sockaddr_in name;
    int listener = tcp_listener(&name, 5), client = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(connect(client, (struct sockaddr *) &name, sizeof(name)) == 0, "a connection");
    int server = accept(listener, NULL, NULL);
    CHECK(send(client, "0123456789", 10, 0) == 10, "ten bytes");
    memset(in, '.', sizeof(in));
    CHECK(recv(server, in, 4, MSG_TRUNC) == 4 && memcmp(in, "....", 4) == 0, "four thrown away");
    struct iovec room = {in, 2};
    struct msghdr message = {.msg_iov = &room, .msg_iovlen = 1};
    CHECK(recvmsg(server, &message, MSG_TRUNC) == 2 && memcmp(in, "..", 2) == 0, "two more");
    CHECK(recv(server, in, sizeof(in), 0) == 4 && memcmp(in, "6789.", 5) == 0, "the rest");
    close(client);
    close(server);
    close(listener);
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) == 0, "a pair");
    for (int i = 0; i < 4; i++)
        CHECK(send(pair[0], out, sizeof(out), 0) == sizeof(out), "a datagram");
    memset(in, '.', sizeof(in));
    struct iovec parts[2] = {{in, 3}, {in + 8, 2}};
    struct mmsghdr several[2] = {{.msg_hdr = {.msg_iov = parts, .msg_iovlen = 2}},
            {.msg_hdr = {.msg_iov = parts, .msg_iovlen = 2}}};
    CHECK(recvmmsg(pair[1], several, 2, MSG_TRUNC, NULL) == 2 && several[0].msg_len == sizeof(out) &&
            several[1].msg_len == sizeof(out), "recvmmsg tells the whole lengths");
    CHECK(memcmp(in, "xxx.....xx......", 16) == 0, "and writes what there is room for");
    CHECK(read(pair[1], in, 5) == 5 && recv(pair[1], NULL, 0, MSG_TRUNC) == sizeof(out), "read, and no room at all");
    close(pair[0]);
    close(pair[1]);
}

static void *slow_reader(void *arg) {
    static char data[65536];
    long total = 0;
    for (ssize_t n; (n = read(*(int *) arg, data, sizeof(data))) > 0; usleep(500))
        total += n;
    return (void *) total;
}

// A send that waits gives all it has; one that must not wait does not, on a
// socket that otherwise does.
static void sends(void) {
    static char data[3000000];
    struct sockaddr_in name;
    int listener = tcp_listener(&name, 5);
    for (int tcp = 0; tcp < 2; tcp++) {
        int pair[2];
        if (tcp) {
            pair[0] = socket(AF_INET, SOCK_STREAM, 0);
            CHECK(connect(pair[0], (struct sockaddr *) &name, sizeof(name)) == 0, "a connection");
            pair[1] = accept(listener, NULL, NULL);
        } else {
            CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0, "a pair");
        }
        pthread_t thread;
        void *total = NULL;
        pthread_create(&thread, NULL, slow_reader, &pair[1]);
        CHECK(write(pair[0], data, sizeof(data)) == sizeof(data), "write waits until all is sent");
        CHECK(send(pair[0], data, sizeof(data), 0) == sizeof(data), "and send");
        shutdown(pair[0], SHUT_WR);
        pthread_join(thread, &total);
        CHECK((long) total == 2 * (long) sizeof(data), "all arrives");
        close(pair[0]);
        close(pair[1]);
    }
    close(listener);
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0, "a pair");
    long start = now_ms(), sent = 0;
    ssize_t n;
    while ((n = send(pair[0], data, 100000, MSG_DONTWAIT)) > 0)
        sent += n;
    CHECK(n == -1 && errno == EAGAIN && sent > 0 && now_ms() - start < 1000, "MSG_DONTWAIT does not wait");
    struct timeval limit = {.tv_usec = 100000};
    setsockopt(pair[0], SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
    CHECK(write(pair[0], data, 100000) == -1 && errno == EAGAIN, "SO_SNDTIMEO");
    close(pair[0]);
    close(pair[1]);
}

// A datagram for a receiver whose queue is full, from a socket not connected
// to it: the wait ends with the socket's time, and does not use the processor.
static void full_receiver(void) {
    struct sockaddr_un name = {.sun_family = AF_UNIX, .sun_path = "full-receiver"};
    unlink(name.sun_path);
    int to = socket(AF_UNIX, SOCK_DGRAM, 0), from = socket(AF_UNIX, SOCK_DGRAM, 0);
    CHECK(bind(to, (struct sockaddr *) &name, sizeof(name)) == 0, "a receiver");
    char data[1000] = {0};
    int sent = 0;
    while (sent < 100000 && sendto(from, data, sizeof(data), MSG_DONTWAIT, (struct sockaddr *) &name,
            sizeof(name)) == sizeof(data))
        sent++;
    CHECK(sent > 0 && errno == EAGAIN, "a full queue");
    struct timeval limit = {.tv_usec = 300000};
    setsockopt(from, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
    struct timespec before, after;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &before);
    long start = now_ms();
    CHECK(sendto(from, data, sizeof(data), 0, (struct sockaddr *) &name, sizeof(name)) == -1 &&
            errno == EAGAIN, "the time of the socket is over");
    long took = now_ms() - start;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &after);
    long busy = (after.tv_sec - before.tv_sec) * 1000 + (after.tv_nsec - before.tv_nsec) / 1000000;
    CHECK(took >= 250 && took < 5000, "after that time");
    CHECK(busy < 200, "the wait is a wait");
    close(from);
    close(to);
    unlink(name.sun_path);
}

static void *late_accept(void *arg) {
    usleep(300000);
    close(accept(*(int *) arg, NULL, NULL));
    return NULL;
}

// A listener with a full queue is not a refusal.
static void full_unix_queue(void) {
    struct sockaddr_un at = {.sun_family = AF_UNIX, .sun_path = "full"};
    int listener = socket(AF_UNIX, SOCK_STREAM, 0), clients[64], n = 0;
    CHECK(bind(listener, (struct sockaddr *) &at, sizeof(at)) == 0 && listen(listener, 2) == 0, "a listener");
    for (; n < 64; n++) {
        clients[n] = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
        if (connect(clients[n], (struct sockaddr *) &at, sizeof(at)) != 0)
            break;
    }
    CHECK(n > 0 && n < 64 && errno == EAGAIN, "a full queue says EAGAIN");
    pthread_t thread;
    pthread_create(&thread, NULL, late_accept, &listener);
    int client = socket(AF_UNIX, SOCK_STREAM, 0);
    long start = now_ms();
    CHECK(connect(client, (struct sockaddr *) &at, sizeof(at)) == 0, "connect waits for room");
    CHECK(now_ms() - start >= 200, "until there is room");
    pthread_join(thread, NULL);
    struct timeval limit = {.tv_usec = 100000};
    int late = socket(AF_UNIX, SOCK_STREAM, 0);
    setsockopt(late, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
    CHECK(connect(late, (struct sockaddr *) &at, sizeof(at)) == -1 && errno == EAGAIN, "for as long as SO_SNDTIMEO says");
    close(listener);
    CHECK(connect(late, (struct sockaddr *) &at, sizeof(at)) == -1 && errno == ECONNREFUSED, "a listener that is gone");
    close(late);
    close(client);
    for (int i = 0; i <= n && i < 64; i++)
        close(clients[i]);
    unlink("full");
}

// More open files than the host gives one process (10240 on Darwin), in four
// processes of the guest: calls may fail, but what is there goes on, and all of
// it works again afterwards.
static void host_descriptors(void) {
    int ready[2], leave[2];
    CHECK(pipe(ready) == 0 && pipe(leave) == 0, "pipes");
    pid_t child[4];
    struct rlimit limit;
    getrlimit(RLIMIT_NOFILE, &limit);
    limit.rlim_cur = limit.rlim_max < 4096 ? limit.rlim_max : 4096;
    close(open("file", O_CREAT | O_WRONLY, 0644));
    for (int i = 0; i < 4; i++) {
        child[i] = fork();
        if (child[i] == 0) {
            close(leave[1]);
            setrlimit(RLIMIT_NOFILE, &limit);
            for (int n = 0; n < 4000 && open("file", O_RDONLY) >= 0; n++)
                ;
            char byte = 0;
            _exit(write(ready[1], &byte, 1) != 1 || read(leave[0], &byte, 1) != 0);
        }
    }
    close(leave[0]);
    char byte;
    for (int i = 0; i < 4; i++)
        CHECK(read(ready[0], &byte, 1) == 1, "a process with many files");
    int failed = 0;
    for (int i = 0; i < 20; i++) {
        failed += mkdir("full", 0755) != 0;
        failed += rename("file", "file2") != 0;
        failed += rename("file2", "file") != 0;
        struct stat info;
        failed += stat("file", &info) != 0;
        int fd = open("new", O_CREAT | O_RDWR, 0644), made[2];
        failed += fd < 0;
        close(fd);
        failed += socketpair(AF_UNIX, SOCK_STREAM, 0, made) != 0;
        if (failed == 0) {
            close(made[0]);
            close(made[1]);
        }
        unlink("new");
        rmdir("full");
        pid_t pid = fork();
        if (pid == 0) {
            execl("/bin/true", "true", (char *) NULL);
            _exit(1);
        }
        if (pid > 0)
            waitpid(pid, NULL, 0);
    }
    close(leave[1]);
    for (int i = 0; i < 4; i++) {
        int status = -1;
        CHECK(waitpid(child[i], &status, 0) == child[i] && status == 0, "it ends well");
    }
    close(ready[0]);
    close(ready[1]);
    rename("file2", "file");
    unlink("new");
    rmdir("full");
    CHECK(mkdir("after", 0755) == 0 && rmdir("after") == 0 && unlink("file") == 0, "files work again");
}

// A timer for each of many descriptors: each fires.
static void many_timers(void) {
    int timers[600], n = 0;
    for (; n < 600; n++) {
        timers[n] = timerfd_create(CLOCK_MONOTONIC, 0);
        struct itimerspec at = {.it_value.tv_nsec = 200000000};
        if (timers[n] < 0 || timerfd_settime(timers[n], 0, &at, NULL) < 0)
            break;
    }
    CHECK(n == 600, "timers");
    int fired = 0;
    for (int i = 0; i < n; i++) {
        uint64_t count = 0;
        struct pollfd ready = {.fd = timers[i], .events = POLLIN};
        fired += poll(&ready, 1, 3000) == 1 && read(timers[i], &count, 8) == 8 && count == 1;
        close(timers[i]);
    }
    CHECK(fired == n, "each timer fires once");
}

// A signal that ends a program finds it however short a time it has been in a
// call that waits in the host.
static void signal_at_the_door(void) {
    struct sockaddr_in name;
    int listener = tcp_listener(&name, 5);
    int locked = open("lock", O_CREAT | O_RDWR, 0644);
    CHECK(flock(locked, LOCK_EX) == 0, "a lock");
    atomic_int *here = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    static const char *const calls[] = {"accept", "flock", "read", "write"};
    static char filler[4096];
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0, "a pair");
    for (int call = 0; call < 4; call++) {
        int stuck = 0;
        while (call == 3 && send(pair[0], filler, sizeof(filler), MSG_DONTWAIT) > 0)
            ;
        for (int i = 0; i < 400 && stuck < 3; i++) {
            *here = 0;
            pid_t pid = fork();
            if (pid == 0) {
                int again = call == 1 ? open("lock", O_RDWR) : -1;
                *here = 1;
                if (call == 0)
                    accept(listener, NULL, NULL);
                else if (call == 1)
                    flock(again, LOCK_EX);
                else if (call == 2)
                    call = (int) read(pair[0], &again, 1);
                else
                    call = (int) write(pair[0], filler, sizeof(filler));
                _exit(1);
            }
            while (*here == 0)
                sched_yield();
            for (volatile int spin = 0; spin < (i % 50) * 10; spin++)
                ;
            kill(pid, SIGTERM);
            int status = 0;
            pid_t gone = 0;
            for (long end = now_ms() + 2000; (gone = waitpid(pid, &status, WNOHANG)) == 0 && now_ms() < end;)
                usleep(100);
            if (gone == 0) {
                stuck++;
                kill(pid, SIGKILL);
                waitpid(pid, &status, 0);
            }
        }
        if (stuck != 0) {
            printf("FAIL SIGTERM is lost on the way into %s\n", calls[call]);
            failures++;
        }
    }
    munmap(here, 4096);
    close(pair[0]);
    close(pair[1]);
    close(locked);
    close(listener);
    unlink("lock");
}

// A receive into memory that is not there must not keep the descriptors that
// came with the message. The guest cannot see one that the app holds, so this
// makes more such calls than the app may have files open.
static void faulting_receives(void) {
    int end[2], pair[2], done = 0;
    CHECK(pipe(end) == 0, "a pipe");
    char byte = 'x';
    union {
        struct cmsghdr header;
        char room[CMSG_SPACE(sizeof(int))];
    } control;
    for (; done < 11000; done++) {
        struct iovec data = {&byte, 1};
        memset(&control, 0, sizeof(control));
        struct msghdr msg = {.msg_iov = &data, .msg_iovlen = 1, .msg_control = &control, .msg_controllen = sizeof(control)};
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cmsg), &end[1], sizeof(int));
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) < 0)
            break;
        bool sent = sendmsg(pair[0], &msg, 0) == 1;
        data.iov_base = (void *) 16;
        msg.msg_controllen = sizeof(control);
        bool faulted = sent && recvmsg(pair[1], &msg, MSG_DONTWAIT) == -1 && errno == EFAULT;
        close(pair[0]);
        close(pair[1]);
        if (!faulted)
            break;
    }
    if (done != 11000)
        printf("after %d receives:\n", done);
    CHECK(done == 11000, "receives where there is no memory cost nothing");
    close(end[1]);
    struct pollfd hangup = {.fd = end[0], .events = POLLIN};
    CHECK(poll(&hangup, 1, 3000) == 1 && read(end[0], &byte, 1) == 0, "the descriptor sent is closed");
    close(end[0]);
}

int main(void) {
    alarm(120);
    // Every line at once, also of a run that ends early.
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    char dir[] = "/tmp/edges-hostcalls-XXXXXX";
    if (mkdtemp(dir) == NULL || chdir(dir) < 0) {
        perror("a folder for the test");
        return 1;
    }
    shrinking_folder(200, 2048);
    shrinking_folder(1500, 2048);
    shrinking_folder(600, 200);
    folder_positions();
    long_path();
    append_at_offset();
    datagrams();
    accepted_socket();
    linger_time();
    interrupted_connect(true);
    interrupted_connect(false);
    connected_once();
    cut_receives();
    sends();
    full_receiver();
    full_unix_queue();
    many_timers();
    signal_at_the_door();
    host_descriptors();
    faulting_receives();
    CHECK(chdir("/") == 0 && rmdir(dir) == 0, "nothing else left");
    if (failures == 0)
        puts("edges_hostcalls: ok");
    return failures != 0;
}
