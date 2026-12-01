// termios bus: guest client for the host bus (docs/HOST_BUS.md).
//
//   termios bus [-t SECONDS] list
//   termios bus [-t SECONDS] call [-b] SERVICE METHOD [PARAMS]
//   termios bus [-t SECONDS] stream SERVICE METHOD [PARAMS]
//   termios bus [-t SECONDS] listen [-n COUNT] SERVICE METHOD [PARAMS]
//
// call prints the reply; with -b the params are read raw from standard input
// and the raw reply is written to standard output. stream copies standard
// input to the channel and the channel to standard output, half-closing each
// direction at end of file. listen prints one line per event.
//
// Exit status: 0 success, 1 service error, 2 usage, 69 bus or service
// unavailable, 77 refused by policy, 124 timeout, 130 interrupted.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "termios_bus.h"

#define EXIT_SERVICE 1
#define EXIT_USAGE 2
#define EXIT_UNAVAILABLE 69
#define EXIT_DENIED 77
#define EXIT_TIMEOUT 124
#define EXIT_INTERRUPTED 130

static volatile sig_atomic_t interrupted;

static void on_signal(int sig) {
    interrupted = sig;
}

static void usage(void) {
    fputs("usage: termios bus [-t SECONDS] list\n"
          "       termios bus [-t SECONDS] call [-b] SERVICE METHOD [PARAMS]\n"
          "       termios bus [-t SECONDS] stream SERVICE METHOD [PARAMS]\n"
          "       termios bus [-t SECONDS] listen [-n COUNT] SERVICE METHOD [PARAMS]\n", stderr);
    exit(EXIT_USAGE);
}

static int exit_for_errno(int e) {
    switch (e) {
        case EACCES: case EPERM: return EXIT_DENIED;
        case ENOENT: case ENXIO: case ENODEV: return EXIT_UNAVAILABLE;
        case ETIMEDOUT: return EXIT_TIMEOUT;
        case ECANCELED: case EINTR: return EXIT_INTERRUPTED;
        default: return EXIT_SERVICE;
    }
}

static int exit_interrupted(void) {
    return interrupted == SIGTERM ? 143 : EXIT_INTERRUPTED;
}

static void print_error_frame(const struct tb_frame *f) {
    fprintf(stderr, "termios bus: %s\n", f->payload ? (const char *) f->payload : "error");
}

static int open_bus(struct tb_conn *c) {
    int err = tb_open(c);
    if (err < 0) {
        fprintf(stderr, "termios bus: cannot open %s: %s\n",
                getenv("TERMIOS_BUS") ? getenv("TERMIOS_BUS") : TB_DEVICE, strerror(-err));
        exit(EXIT_UNAVAILABLE);
    }
    return 0;
}

static int write_all(int fd, const void *buf, size_t len) {
    const char *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR && !interrupted)
                continue;
            return -errno;
        }
        p += n;
        len -= (size_t) n;
    }
    return 0;
}

static uint8_t *read_stdin_all(size_t *len) {
    size_t cap = 4096, n = 0;
    uint8_t *buf = malloc(cap);
    for (;;) {
        if (buf == NULL)
            return NULL;
        ssize_t r = read(0, buf + n, cap - n);
        if (r < 0) {
            if (errno == EINTR && !interrupted)
                continue;
            free(buf);
            return NULL;
        }
        if (r == 0)
            break;
        n += (size_t) r;
        if (n > TB_MAX_PAYLOAD)
            break;
        if (n == cap) {
            cap *= 2;
            buf = realloc(buf, cap);
        }
    }
    *len = n;
    return buf;
}

static int cmd_call(int timeout_s, bool binary, const char *svc, const char *method, const char *params) {
    struct tb_conn c;
    open_bus(&c);
    uint8_t *raw = NULL;
    size_t len = params ? strlen(params) : 0;
    if (binary) {
        raw = read_stdin_all(&len);
        if (raw == NULL || len > TB_MAX_PAYLOAD) {
            fprintf(stderr, "termios bus: params too large or unreadable\n");
            return EXIT_USAGE;
        }
    }
    struct tb_frame reply;
    int err = tb_call(&c, svc, method, binary ? raw : (const void *) params, len,
            binary ? TB_F_BINARY : 0, (uint32_t) timeout_s * 1000, &reply);
    free(raw);
    if (err == -EINTR && interrupted)
        return exit_interrupted();
    if (err == -EINVAL && reply.payload == NULL) {
        fprintf(stderr, "termios bus: invalid service or method name\n");
        return EXIT_USAGE;
    }
    if (err < 0 && reply.payload == NULL) {
        fprintf(stderr, "termios bus: %s\n", strerror(-err));
        return exit_for_errno(-err);
    }
    if (err < 0) {
        print_error_frame(&reply);
        tb_frame_free(&reply);
        return exit_for_errno(-err);
    }
    if (binary) {
        write_all(1, reply.payload, reply.hdr.len);
    } else {
        write_all(1, reply.payload, reply.hdr.len);
        write_all(1, "\n", 1);
    }
    tb_frame_free(&reply);
    tb_close(&c);
    return 0;
}

// Waits for the END frame of chan after a CLOSE. Returns an exit status.
static int finish(struct tb_conn *c, uint32_t chan, int64_t deadline) {
    for (;;) {
        struct tb_frame f;
        int err = tb_recv(c, &f, deadline);
        if (err < 0)
            return err == -ETIMEDOUT ? EXIT_TIMEOUT : 0;
        bool end = f.hdr.chan == chan && (f.hdr.flags & TB_F_END);
        int status = 0;
        if (end && f.hdr.type == TB_ERROR) {
            print_error_frame(&f);
            status = exit_for_errno(tb_error_errno(&f));
        }
        tb_frame_free(&f);
        if (end)
            return status;
    }
}

static int cmd_stream(int timeout_s, bool listen_only, long count, const char *svc,
        const char *method, const char *params) {
    struct tb_conn c;
    open_bus(&c);
    int64_t chan = tb_open_chan(&c, svc, method, params, params ? strlen(params) : 0, 0, 0);
    if (chan < 0) {
        fprintf(stderr, "termios bus: %s\n", chan == -EINVAL ? "invalid service or method name" : strerror((int) -chan));
        return chan == -EINVAL ? EXIT_USAGE : EXIT_UNAVAILABLE;
    }
    int64_t deadline = timeout_s ? tb_now_ms() + (int64_t) timeout_s * 1000 : -1;
    uint32_t credit = TB_WINDOW;
    bool in_eof = listen_only, out_eof = listen_only ? true : false, host_eof = false;
    long events = 0;
    static uint8_t buf[16384];
    int status = 0;
    for (;;) {
        if (interrupted) {
            tb_send(&c, TB_CLOSE, 0, (uint32_t) chan, 0, NULL, 0);
            finish(&c, (uint32_t) chan, tb_now_ms() + 2000);
            return exit_interrupted();
        }
        if (deadline >= 0 && tb_now_ms() >= deadline) {
            tb_send(&c, TB_CLOSE, 0, (uint32_t) chan, 0, NULL, 0);
            finish(&c, (uint32_t) chan, tb_now_ms() + 2000);
            fprintf(stderr, "termios bus: timed out\n");
            return EXIT_TIMEOUT;
        }
        if (!listen_only && host_eof && in_eof) {
            tb_send(&c, TB_CLOSE, 0, (uint32_t) chan, 0, NULL, 0);
            return finish(&c, (uint32_t) chan, tb_now_ms() + 5000);
        }
        struct pollfd pfd[2] = {{.fd = c.fd, .events = POLLIN}, {.fd = 0, .events = POLLIN}};
        int nfds = (!in_eof && credit > 0) ? 2 : 1;
        int wait = -1;
        if (deadline >= 0) {
            int64_t left = deadline - tb_now_ms();
            wait = left < 0 ? 0 : (int) (left > 1000000 ? 1000000 : left);
        }
        if (c.have > 0)
            wait = 0; // buffered frame bytes
        int r = poll(pfd, (nfds_t) nfds, wait);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            return EXIT_SERVICE;
        }
        if (nfds == 2 && (pfd[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            size_t want = credit < sizeof(buf) ? credit : sizeof(buf);
            ssize_t n = read(0, buf, want);
            if (n < 0 && errno != EINTR && errno != EAGAIN)
                n = 0;
            if (n > 0) {
                if (tb_send(&c, TB_DATA, 0, (uint32_t) chan, 0, buf, (size_t) n) < 0)
                    return EXIT_SERVICE;
                credit -= (uint32_t) n;
            } else if (n == 0) {
                tb_send(&c, TB_DATA, TB_F_EOF, (uint32_t) chan, 0, NULL, 0);
                in_eof = true;
            }
        }
        if (!(pfd[0].revents & (POLLIN | POLLHUP | POLLERR)) && c.have == 0)
            continue;
        struct tb_frame f;
        int err = tb_recv(&c, &f, deadline);
        if (err == -EINTR)
            continue;
        if (err < 0)
            return err == -ETIMEDOUT ? EXIT_TIMEOUT : EXIT_SERVICE;
        if (f.hdr.chan != (uint32_t) chan) {
            tb_frame_free(&f);
            continue;
        }
        switch (f.hdr.type) {
            case TB_CREDIT:
                credit += f.hdr.arg;
                break;
            case TB_DATA:
                if (f.hdr.len > 0) {
                    if (out_eof || write_all(1, f.payload, f.hdr.len) < 0) {
                        // Standard output is gone: stop the channel.
                        out_eof = true;
                        tb_send(&c, TB_CLOSE, 0, (uint32_t) chan, 0, NULL, 0);
                        tb_frame_free(&f);
                        finish(&c, (uint32_t) chan, tb_now_ms() + 2000);
                        return EXIT_SERVICE;
                    }
                    tb_send(&c, TB_CREDIT, 0, (uint32_t) chan, f.hdr.len, NULL, 0);
                }
                if (f.hdr.flags & TB_F_EOF)
                    host_eof = true;
                break;
            case TB_EVENT:
                if (write_all(1, f.payload, f.hdr.len) < 0 || write_all(1, "\n", 1) < 0) {
                    tb_send(&c, TB_CLOSE, 0, (uint32_t) chan, 0, NULL, 0);
                    tb_frame_free(&f);
                    finish(&c, (uint32_t) chan, tb_now_ms() + 2000);
                    return EXIT_SERVICE;
                }
                if (f.hdr.len > 0)
                    tb_send(&c, TB_CREDIT, 0, (uint32_t) chan, f.hdr.len, NULL, 0);
                if (count > 0 && ++events >= count) {
                    tb_send(&c, TB_CLOSE, 0, (uint32_t) chan, 0, NULL, 0);
                    tb_frame_free(&f);
                    return finish(&c, (uint32_t) chan, tb_now_ms() + 5000);
                }
                break;
            case TB_ERROR:
            case TB_CLOSE:
                if (f.hdr.flags & TB_F_END) {
                    if (f.hdr.type == TB_ERROR) {
                        print_error_frame(&f);
                        status = exit_for_errno(tb_error_errno(&f));
                    }
                    tb_frame_free(&f);
                    return status;
                }
                break;
            default:
                break;
        }
        tb_frame_free(&f);
    }
}

int main(int argc, char **argv) {
    int timeout_s = -1;
    int i = 1;
    while (i < argc && argv[i][0] == '-') {
        if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) {
            timeout_s = atoi(argv[i + 1]);
            i += 2;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage();
        } else {
            usage();
        }
    }
    if (i >= argc)
        usage();
    struct sigaction sa = {0};
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    const char *cmd = argv[i++];
    if (strcmp(cmd, "list") == 0) {
        if (i != argc)
            usage();
        return cmd_call(timeout_s < 0 ? 30 : timeout_s, false, "bus", "list", NULL);
    }
    if (strcmp(cmd, "call") == 0) {
        bool binary = false;
        if (i < argc && strcmp(argv[i], "-b") == 0) {
            binary = true;
            i++;
        }
        if (argc - i < 2 || argc - i > 3 || (binary && argc - i != 2))
            usage();
        return cmd_call(timeout_s < 0 ? 30 : timeout_s, binary, argv[i], argv[i + 1],
                argc - i == 3 ? argv[i + 2] : NULL);
    }
    if (strcmp(cmd, "stream") == 0 || strcmp(cmd, "listen") == 0) {
        bool listen = cmd[0] == 'l';
        long count = 0;
        if (listen && i + 1 < argc && strcmp(argv[i], "-n") == 0) {
            count = atol(argv[i + 1]);
            i += 2;
        }
        if (argc - i < 2 || argc - i > 3)
            usage();
        return cmd_stream(timeout_s < 0 ? 0 : timeout_s, listen, count, argv[i], argv[i + 1],
                argc - i == 3 ? argv[i + 2] : NULL);
    }
    usage();
    return EXIT_USAGE;
}
