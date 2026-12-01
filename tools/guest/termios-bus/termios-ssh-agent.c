// termios-ssh-agent: serves SSH_AUTH_SOCK in the guest and forwards each
// agent message to the host bus service "ssh-agent". Keys stay on the host;
// every signature passes the host's policy (docs/HOST_BUS.md).
//
//   termios-ssh-agent [-D] [-a SOCKET] [-s SERVICE] [-t SECONDS]
//
// Without -D the agent detaches and prints shell commands that set
// SSH_AUTH_SOCK and SSH_AGENT_PID, like ssh-agent(1). A refused or failed
// bus call is answered with SSH_AGENT_FAILURE.
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include "termios_bus.h"

#define MAX_MSG (256 * 1024)

static const char *service = "ssh-agent";
static unsigned timeout_s = 120; // a host prompt may wait for the user
static char sock_path[108];
static char sock_dir[96];

static int read_full(int fd, void *buf, size_t len) {
    uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        p += n;
        len -= (size_t) n;
    }
    return 0;
}

static int write_full(int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        p += n;
        len -= (size_t) n;
    }
    return 0;
}

static const char *method_for(uint8_t type) {
    switch (type) {
        case 11: return "request-identities";
        case 13: return "sign";
        default: return "message";
    }
}

static void serve_client(int client) {
    struct tb_conn bus;
    bool have_bus = tb_open(&bus) == 0;
    uint8_t *msg = malloc(MAX_MSG);
    if (msg == NULL)
        return;
    for (;;) {
        uint8_t hdr[4];
        if (read_full(client, hdr, 4) < 0)
            break;
        uint32_t len = (uint32_t) hdr[0] << 24 | (uint32_t) hdr[1] << 16 | (uint32_t) hdr[2] << 8 | hdr[3];
        if (len == 0 || len > MAX_MSG || read_full(client, msg, len) < 0)
            break;
        struct tb_frame reply = {0};
        int err = -EPIPE;
        if (have_bus && len <= TB_MAX_PAYLOAD - 2 * (TB_MAX_NAME + 1))
            err = tb_call(&bus, service, method_for(msg[0]), msg, len, TB_F_BINARY,
                    timeout_s * 1000, &reply);
        if (err == -EPIPE || err == -EPROTO) {
            // The bus connection is unusable; reopen for the next message.
            if (have_bus)
                tb_close(&bus);
            have_bus = tb_open(&bus) == 0;
        }
        uint8_t out_hdr[4];
        if (err == 0 && reply.hdr.len > 0) {
            uint32_t n = reply.hdr.len;
            out_hdr[0] = (uint8_t) (n >> 24); out_hdr[1] = (uint8_t) (n >> 16);
            out_hdr[2] = (uint8_t) (n >> 8); out_hdr[3] = (uint8_t) n;
            if (write_full(client, out_hdr, 4) < 0 || write_full(client, reply.payload, n) < 0) {
                tb_frame_free(&reply);
                break;
            }
        } else {
            static const uint8_t failure[5] = {0, 0, 0, 1, 5};
            if (write_full(client, failure, sizeof(failure)) < 0) {
                tb_frame_free(&reply);
                break;
            }
        }
        tb_frame_free(&reply);
    }
    free(msg);
    if (have_bus)
        tb_close(&bus);
}

static void cleanup(void) {
    if (sock_path[0])
        unlink(sock_path);
    if (sock_dir[0])
        rmdir(sock_dir);
}

static void on_term(int sig) {
    (void) sig;
    cleanup();
    _exit(0);
}

int main(int argc, char **argv) {
    bool foreground = false;
    const char *path = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "Da:s:t:")) != -1) {
        switch (opt) {
            case 'D': foreground = true; break;
            case 'a': path = optarg; break;
            case 's': service = optarg; break;
            case 't': timeout_s = (unsigned) atoi(optarg); break;
            default:
                fprintf(stderr, "usage: termios-ssh-agent [-D] [-a SOCKET] [-s SERVICE] [-t SECONDS]\n");
                return 2;
        }
    }
    umask(077);
    if (path == NULL) {
        const char *tmp = getenv("TMPDIR");
        snprintf(sock_dir, sizeof(sock_dir), "%s/termios-ssh-XXXXXX", tmp && *tmp ? tmp : "/tmp");
        if (mkdtemp(sock_dir) == NULL) {
            perror("termios-ssh-agent: mkdtemp");
            return 1;
        }
        snprintf(sock_path, sizeof(sock_path), "%s/agent.%d", sock_dir, (int) getpid());
    } else {
        if (strlen(path) >= sizeof(sock_path)) {
            fprintf(stderr, "termios-ssh-agent: socket path too long\n");
            return 2;
        }
        snprintf(sock_path, sizeof(sock_path), "%s", path);
    }
    int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (lfd < 0 || bind(lfd, (struct sockaddr *) &addr, sizeof(addr)) < 0 || listen(lfd, 16) < 0) {
        perror("termios-ssh-agent: socket");
        cleanup();
        return 1;
    }
    if (!foreground) {
        pid_t pid = fork();
        if (pid < 0) {
            perror("termios-ssh-agent: fork");
            return 1;
        }
        if (pid > 0) {
            printf("SSH_AUTH_SOCK=%s; export SSH_AUTH_SOCK;\nSSH_AGENT_PID=%d; export SSH_AGENT_PID;\n"
                    "echo Agent pid %d;\n", sock_path, (int) pid, (int) pid);
            return 0;
        }
        setsid();
        int null = open("/dev/null", O_RDWR);
        if (null >= 0) {
            dup2(null, 0);
            dup2(null, 1);
            if (null > 2)
                close(null);
        }
    }
    struct sigaction sa = {0};
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sa.sa_flags = SA_NOCLDWAIT;
    sigaction(SIGCHLD, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    for (;;) {
        int client = accept(lfd, NULL, NULL);
        if (client < 0) {
            if (errno == EINTR)
                continue;
            perror("termios-ssh-agent: accept");
            break;
        }
        pid_t pid = fork();
        if (pid == 0) {
            close(lfd);
            serve_client(client);
            _exit(0);
        }
        close(client);
    }
    cleanup();
    return 1;
}
