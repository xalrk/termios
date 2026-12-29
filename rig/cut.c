// MSG_TRUNC: no more bytes than were asked for, and nothing from a TCP socket.
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
static char data[65536], buf[140000];
static int bad(const char *what) { printf("cut: FAIL %s\n", what); return 1; }
int main(void) {
    int sv[2];
    memset(data, 'x', sizeof(data));
    socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0, sv);
    if (write(sv[0], data, sizeof(data)) != sizeof(data)) return bad("write");
    for (int i = 0; i < 300; i++) {
        memset(buf, 0, sizeof(buf));
        if (recv(sv[1], buf, 1000, MSG_PEEK | MSG_TRUNC) != sizeof(data)) return bad("length");
        for (int at = 1000; at < (int) sizeof(buf); at++) if (buf[at]) return bad("bytes past the buffer");
    }
    int listener = socket(AF_INET, SOCK_STREAM, 0), one = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(addr);
    bind(listener, (void *) &addr, len); listen(listener, 1); getsockname(listener, (void *) &addr, &len);
    connect(one, (void *) &addr, len);
    int two = accept(listener, 0, 0);
    for (int way = 0; way < 2; way++)
        for (int i = 0; i < 100; i++) {
            memset(buf, 'k', sizeof(buf));
            if (send(one, data, 4000, 0) != 4000) return bad("send");
            struct iovec iov = {buf, 4000};
            struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
            int got = way ? recvmsg(two, &msg, MSG_TRUNC | MSG_WAITALL) : recv(two, buf, 4000, MSG_TRUNC | MSG_WAITALL);
            if (got != 4000) return bad("TCP length");
            for (int at = 0; at < (int) sizeof(buf); at++) if (buf[at] != 'k') return bad(way ? "TCP bytes, recvmsg" : "TCP bytes, recv");
        }
    puts("cut: ok");
    return 0;
}
