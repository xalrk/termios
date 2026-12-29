// listen() called again on a socket that already listens succeeds, as on
// Linux, and leaves nothing behind once the socket closes. The emulator
// linked such a socket twice into its list of listening sockets, so after
// close the list named freed memory and the next listen() wrote into it
// (a heap use-after-free that AddressSanitizer reports). A forked child
// listening on the inherited socket shares the same open file and is
// checked too.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
    if (!ok)
        failures++;
}

static int loopback_listener(int times) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0)
        return -1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(s, (struct sockaddr *) &a, sizeof(a)) < 0) {
        close(s);
        return -1;
    }
    for (int i = 0; i < times; i++) {
        if (listen(s, 4 + i) < 0) {
            close(s);
            return -1;
        }
    }
    return s;
}

// A connection to the listener is accepted.
static int accepts(int s) {
    struct sockaddr_in a;
    socklen_t len = sizeof(a);
    if (getsockname(s, (struct sockaddr *) &a, &len) < 0)
        return 0;
    int c = socket(AF_INET, SOCK_STREAM, 0);
    if (c < 0)
        return 0;
    int ok = connect(c, (struct sockaddr *) &a, sizeof(a)) == 0;
    int n = ok ? accept(s, NULL, NULL) : -1;
    ok = ok && n >= 0;
    if (n >= 0)
        close(n);
    close(c);
    return ok;
}

int main(void) {
    for (int round = 0; round < 50; round++) {
        int s = loopback_listener(3);
        if (s < 0) {
            check(0, "listen three times on one socket");
            break;
        }
        if (round == 0)
            check(accepts(s), "a socket listened on three times accepts");
        close(s);
        // The next listener after the close: this is where the stale list
        // entry was written to.
        int t = loopback_listener(1);
        if (t < 0) {
            check(0, "listen on a new socket after the close");
            break;
        }
        close(t);
    }
    check(1, "50 rounds of listen twice, close, listen again");

    // A child listens again on the inherited socket and exits; the parent
    // closes it, then opens another listener.
    int s = loopback_listener(1);
    pid_t pid = fork();
    if (pid == 0)
        _exit(listen(s, 8) == 0 ? 0 : 1);
    int status = 0;
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "a forked child listens again on the inherited socket");
    check(accepts(s), "the socket still accepts in the parent");
    close(s);
    int t = loopback_listener(2);
    check(t >= 0 && accepts(t), "a new listener after the shared one closed");
    if (t >= 0)
        close(t);

    printf("listen-twice: %d failure(s)\n", failures);
    return failures != 0;
}
