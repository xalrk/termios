// Watches a host-backed directory (a realfs root or a fakefs bind mount) while
// the test script changes it from outside the emulator. Prints "ready", then
// one normalized line per event until it has printed `want` lines or
// `timeout` seconds pass without an event.
//
//   host-watch DIR WANT TIMEOUT [GUEST_FILE_AT_LINE [nofollow]]
//
// With GUEST_FILE_AT_LINE=N the program creates DIR/guest-file itself after
// printing N events, to check that its own change is reported once (-1: never).
// "nofollow" adds IN_DONT_FOLLOW, to watch a link itself.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc < 4)
        return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *dir = argv[1];
    int want = atoi(argv[2]);
    int timeout = atoi(argv[3]);
    int guest_at = argc > 4 ? atoi(argv[4]) : -1;
    uint32_t flags = argc > 5 && strcmp(argv[5], "nofollow") == 0 ? IN_DONT_FOLLOW : 0;
    int ifd = inotify_init1(IN_NONBLOCK);
    int wd = inotify_add_watch(ifd, dir, flags | IN_CREATE | IN_DELETE | IN_MODIFY | IN_ATTRIB |
            IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE_SELF);
    if (ifd < 0 || wd < 0) {
        printf("watch failed: %s\n", strerror(errno));
        return 1;
    }
    printf("ready\n");
    uint32_t cookies[16];
    int ncookies = 0, printed = 0;
    char buf[8192] __attribute__((aligned(8)));
    while (printed < want) {
        if (printed == guest_at) {
            char path[4096];
            snprintf(path, sizeof(path), "%s/guest-file", dir);
            int fd = open(path, O_WRONLY | O_CREAT, 0644);
            if (fd >= 0)
                close(fd);
            guest_at = -1;
        }
        struct pollfd pfd = {.fd = ifd, .events = POLLIN};
        if (poll(&pfd, 1, timeout * 1000) <= 0) {
            printf("timeout after %d events\n", printed);
            return 1;
        }
        ssize_t n = read(ifd, buf, sizeof(buf));
        for (char *q = buf; n > 0 && q < buf + n;) {
            struct inotify_event *e = (struct inotify_event *) q;
            const char *kind =
                e->mask & IN_CREATE ? "CREATE" : e->mask & IN_DELETE ? "DELETE" :
                e->mask & IN_MODIFY ? "MODIFY" : e->mask & IN_ATTRIB ? "ATTRIB" :
                e->mask & IN_MOVED_FROM ? "MOVED_FROM" : e->mask & IN_MOVED_TO ? "MOVED_TO" :
                e->mask & IN_DELETE_SELF ? "DELETE_SELF" : e->mask & IN_IGNORED ? "IGNORED" : "OTHER";
            int label = 0;
            if (e->cookie) {
                for (label = 0; label < ncookies && cookies[label] != e->cookie; label++) {}
                if (label == ncookies && ncookies < 16)
                    cookies[ncookies++] = e->cookie;
                label++;
            }
            printf("%s%s", kind, e->mask & IN_ISDIR ? "|ISDIR" : "");
            if (label)
                printf(" cookie=C%d", label);
            if (e->len)
                printf(" %s", e->name);
            printf("\n");
            printed++;
            q += sizeof(*e) + e->len;
        }
    }
    // Anything further (a duplicate of the guest's own change) is an error.
    struct pollfd pfd = {.fd = ifd, .events = POLLIN};
    if (poll(&pfd, 1, 1500) > 0) {
        ssize_t n = read(ifd, buf, sizeof(buf));
        struct inotify_event *e = (struct inotify_event *) buf;
        printf("unexpected extra event: mask=%#x name=%s (%zd bytes)\n", e->mask, e->len ? e->name : "", n);
        return 1;
    }
    printf("host-watch-done\n");
    return 0;
}
