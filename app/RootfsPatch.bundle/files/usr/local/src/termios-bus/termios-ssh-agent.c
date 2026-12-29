// termios ssh-agent: serves SSH_AUTH_SOCK in the guest and forwards each
// agent message to the host bus service "ssh-agent". Keys stay on the host;
// every signature passes the host's policy (docs/HOST_BUS.md).
//
//   termios ssh-agent [-D] [-a SOCKET] [-s SERVICE] [-t SECONDS]
//
// Without -D the agent detaches and prints shell commands that set
// SSH_AUTH_SOCK and SSH_AGENT_PID, like ssh-agent(1). A refused or failed
// bus call is answered with SSH_AGENT_FAILURE.
//
// ssh sends session-bind@openssh.com with the server's host key after key
// exchange. The shim forwards it as the "session-bind" call, preceded by a
// host name hint: the first name of the matching line in ~/.ssh/known_hosts
// or /etc/ssh/ssh_known_hosts (not hashed entries). The host shows the hint as
// the program's claim; it names a server only from its own pinned host keys.
//
// The socket is 0600 in a 0700 directory (XDG_RUNTIME_DIR when it is the
// user's own private directory, else a new one under TMPDIR or /tmp), so only
// processes of the user who started the agent can use it, and every one of
// them can: the host cannot tell which program asked. A refused request is
// answered with SSH_AGENT_FAILURE, and the host's reason goes to stderr.
//
// With -a, a socket at that path that nobody accepts on is replaced. One that
// an agent still serves, or anything else with that name, is an error and
// stays as it is.
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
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
// The process that serves the socket and the file it bound, so that nothing
// else is ever removed: not another agent's socket, and not by a child.
static pid_t sock_owner;
static dev_t sock_dev;
static ino_t sock_ino;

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

static const char b64_alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static void base64(const uint8_t *in, size_t len, char *out) {
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t) in[i] << 16 | (i + 1 < len ? (uint32_t) in[i + 1] << 8 : 0) |
                (i + 2 < len ? in[i + 2] : 0);
        out[o++] = b64_alphabet[(v >> 18) & 63];
        out[o++] = b64_alphabet[(v >> 12) & 63];
        out[o++] = i + 1 < len ? b64_alphabet[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < len ? b64_alphabet[v & 63] : '=';
    }
    out[o] = 0;
}

static uint32_t be32(const uint8_t *p) {
    return (uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3];
}

// The host key of a session-bind@openssh.com message, or NULL.
static const uint8_t *session_bind_host_key(const uint8_t *msg, size_t len, size_t *key_len) {
    static const char name[] = "session-bind@openssh.com";
    if (len < 5 || msg[0] != 27 || be32(msg + 1) != sizeof(name) - 1 || len < 5 + sizeof(name) - 1 + 4 ||
            memcmp(msg + 5, name, sizeof(name) - 1) != 0)
        return NULL;
    const uint8_t *p = msg + 5 + sizeof(name) - 1;
    uint32_t n = be32(p);
    if (n > len - (size_t) (p + 4 - msg))
        return NULL;
    *key_len = n;
    return p + 4;
}

// First host name of a known_hosts line whose key matches, into hint.
static bool known_host_hint(const char *path, const char *key_b64, char *hint, size_t cap) {
    FILE *f = fopen(path, "r");
    if (f == NULL)
        return false;
    char line[16384];
    bool found = false;
    while (!found && fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '@' || line[0] == '|' || line[0] == '\n')
            continue;
        char *save = NULL;
        char *hosts = strtok_r(line, " \t\r\n", &save);
        char *type = strtok_r(NULL, " \t\r\n", &save);
        char *key = strtok_r(NULL, " \t\r\n", &save);
        if (hosts == NULL || type == NULL || key == NULL || strcmp(key, key_b64) != 0)
            continue;
        char *comma = strchr(hosts, ',');
        if (comma)
            *comma = 0;
        if (hosts[0] == '!' || strlen(hosts) >= cap)
            continue;
        snprintf(hint, cap, "%s", hosts);
        found = true;
    }
    fclose(f);
    return found;
}

static void host_hint(const uint8_t *key, size_t key_len, char *hint, size_t cap) {
    hint[0] = 0;
    if (key_len > 4096)
        return;
    char b64[5600];
    base64(key, key_len, b64);
    char path[512];
    const char *home = getenv("HOME");
    if (home && *home) {
        snprintf(path, sizeof(path), "%s/.ssh/known_hosts", home);
        if (known_host_hint(path, b64, hint, cap))
            return;
    }
    known_host_hint("/etc/ssh/ssh_known_hosts", b64, hint, cap);
}

static const char *method_for(uint8_t type) {
    switch (type) {
        case 11: return "request-identities";
        case 13: return "sign";
        default: return "message";
    }
}

// tb_call for a client of the socket: when that goes away before the answer,
// the call is canceled, which closes a question that is still open, and
// -ECANCELED is returned.
static int call_for_client(struct tb_conn *c, int client, const char *method, const void *params, size_t len,
        struct tb_frame *reply) {
    int64_t chan = tb_open_chan(c, service, method, params, len, TB_F_BINARY | TB_F_CALL, timeout_s * 1000);
    if (chan < 0)
        return (int) chan;
    // The kernel enforces the timeout; a short margin before giving up.
    int64_t deadline = timeout_s ? tb_now_ms() + (int64_t) timeout_s * 1000 + 2000 : -1;
    for (;;) {
        int err = 0;
        if (c->have == 0) {
            // No events asked for the client: only that it is gone. It may
            // have sent its next message already, which waits its turn.
            struct pollfd fds[2] = {{.fd = c->fd, .events = POLLIN}, {.fd = client}};
            int64_t left = deadline >= 0 ? deadline - tb_now_ms() : -1;
            int ready = deadline >= 0 && left <= 0 ? 0 : poll(fds, 2, (int) left);
            if (ready < 0 && errno == EINTR)
                continue;
            if (ready < 0)
                err = -errno;
            else if (ready == 0)
                err = -ETIMEDOUT;
            else if (fds[1].revents & (POLLHUP | POLLERR | POLLNVAL))
                err = -ECANCELED;
            else if (!fds[0].revents)
                continue;
        }
        struct tb_frame f;
        if (err == 0)
            err = tb_recv(c, &f, deadline);
        if (err == -ETIMEDOUT || err == -EINTR || err == -ECANCELED)
            tb_send(c, TB_CANCEL, 0, (uint32_t) chan, 0, NULL, 0);
        if (err < 0)
            return err;
        if (f.hdr.chan != (uint32_t) chan || !(f.hdr.flags & TB_F_END)) {
            tb_frame_free(&f);
            continue;
        }
        *reply = f;
        if (f.hdr.type == TB_REPLY)
            return 0;
        int e = tb_error_errno(&f);
        return e > 0 ? -e : -EIO;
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
        size_t key_len;
        const uint8_t *host_key = session_bind_host_key(msg, len, &key_len);
        if (have_bus && host_key != NULL && len + 4 + 255 <= TB_MAX_PAYLOAD - 2 * (TB_MAX_NAME + 1)) {
            char hint[256];
            host_hint(host_key, key_len, hint, sizeof(hint));
            uint8_t *params = malloc(4 + strlen(hint) + len);
            if (params != NULL) {
                size_t h = strlen(hint);
                params[0] = (uint8_t) (h >> 24); params[1] = (uint8_t) (h >> 16);
                params[2] = (uint8_t) (h >> 8); params[3] = (uint8_t) h;
                memcpy(params + 4, hint, h);
                memcpy(params + 4 + h, msg, len);
                err = call_for_client(&bus, client, "session-bind", params, 4 + h + len, &reply);
                free(params);
            }
        } else if (have_bus && len <= TB_MAX_PAYLOAD - 2 * (TB_MAX_NAME + 1)) {
            err = call_for_client(&bus, client, method_for(msg[0]), msg, len, &reply);
        }
        if (err == -ECANCELED && reply.payload == NULL)
            break; // the client is gone
        if (err < 0 && reply.payload != NULL && reply.hdr.len > 0) {
            // The host's error JSON: printable ASCII only, one line.
            char text[512];
            size_t n = reply.hdr.len < sizeof(text) - 1 ? reply.hdr.len : sizeof(text) - 1;
            for (size_t i = 0; i < n; i++) {
                uint8_t c = ((const uint8_t *) reply.payload)[i];
                text[i] = c >= 0x20 && c < 0x7f ? (char) c : '?';
            }
            text[n] = 0;
            fprintf(stderr, "termios ssh-agent: refused: %s\n", text);
        }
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
    if (sock_owner != getpid())
        return;
    struct stat st;
    if (lstat(sock_path, &st) == 0 && S_ISSOCK(st.st_mode) && st.st_dev == sock_dev && st.st_ino == sock_ino)
        unlink(sock_path);
    if (sock_dir[0])
        rmdir(sock_dir);
}

// Holds the directory of path while a socket there is looked at and replaced,
// so that two agents started together cannot remove each other's. -1 when
// that is not possible.
static int lock_directory(const char *path) {
    char dir[sizeof(sock_path)];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash == NULL)
        snprintf(dir, sizeof(dir), ".");
    else
        slash[slash == dir ? 1 : 0] = 0;
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    for (int i = 0; fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) < 0; i++) {
        if (i == 20 || (errno != EWOULDBLOCK && errno != EINTR)) {
            close(fd);
            return -1;
        }
        usleep(100000);
    }
    return fd;
}

// Removes the socket at addr if it is a dead one: connecting is refused.
static bool remove_dead_socket(const struct sockaddr_un *addr) {
    struct stat before, now;
    if (lstat(addr->sun_path, &before) < 0 || !S_ISSOCK(before.st_mode))
        return false;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0)
        return false;
    bool refused = connect(fd, (const struct sockaddr *) addr, sizeof(*addr)) < 0 && errno == ECONNREFUSED;
    close(fd);
    return refused && lstat(addr->sun_path, &now) == 0 && S_ISSOCK(now.st_mode) && now.st_dev == before.st_dev &&
            now.st_ino == before.st_ino && unlink(addr->sun_path) == 0;
}

// Binds and listens on sock_path. False with errno set.
static bool make_socket(int fd, bool replace_dead) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    int dir = replace_dead ? lock_directory(sock_path) : -1;
    bool made = bind(fd, (struct sockaddr *) &addr, sizeof(addr)) == 0;
    if (!made && errno == EADDRINUSE && dir >= 0) {
        if (remove_dead_socket(&addr))
            made = bind(fd, (struct sockaddr *) &addr, sizeof(addr)) == 0;
        else
            errno = EADDRINUSE;
    }
    struct stat st;
    if (made && lstat(sock_path, &st) == 0) {
        sock_owner = getpid();
        sock_dev = st.st_dev;
        sock_ino = st.st_ino;
        made = chmod(sock_path, 0600) == 0 && (!sock_dir[0] || chmod(sock_dir, 0700) == 0) && listen(fd, 16) == 0;
    } else {
        made = false;
    }
    int err = errno;
    if (dir >= 0)
        close(dir);
    errno = err;
    return made;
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
                fprintf(stderr, "usage: termios ssh-agent [-D] [-a SOCKET] [-s SERVICE] [-t SECONDS]\n");
                return 2;
        }
    }
    umask(077);
    if (path == NULL) {
        const char *runtime = getenv("XDG_RUNTIME_DIR"), *tmp = getenv("TMPDIR");
        struct stat st;
        const char *base = tmp && *tmp ? tmp : "/tmp";
        // XDG_RUNTIME_DIR only when it is this user's private directory.
        if (runtime && *runtime && stat(runtime, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == getuid() &&
                (st.st_mode & 077) == 0)
            base = runtime;
        snprintf(sock_dir, sizeof(sock_dir), "%s/termios-ssh-XXXXXX", base);
        if (mkdtemp(sock_dir) == NULL) {
            perror("termios ssh-agent: mkdtemp");
            return 1;
        }
        snprintf(sock_path, sizeof(sock_path), "%s/agent.%d", sock_dir, (int) getpid());
    } else {
        if (path[0] == 0 || strlen(path) >= sizeof(sock_path)) {
            fprintf(stderr, "termios ssh-agent: socket path %s\n", path[0] == 0 ? "empty" : "too long");
            return 2;
        }
        snprintf(sock_path, sizeof(sock_path), "%s", path);
    }
    int lfd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (lfd < 0 || !make_socket(lfd, path != NULL)) {
        fprintf(stderr, "termios ssh-agent: %s: %s\n", sock_path, strerror(errno));
        cleanup();
        if (sock_dir[0])
            rmdir(sock_dir); // made here, and empty
        return 1;
    }
    if (!foreground) {
        pid_t pid = fork();
        if (pid < 0) {
            perror("termios ssh-agent: fork");
            cleanup();
            return 1;
        }
        if (pid > 0) {
            printf("SSH_AUTH_SOCK=%s; export SSH_AUTH_SOCK;\nSSH_AGENT_PID=%d; export SSH_AGENT_PID;\n"
                    "echo Agent pid %d;\n", sock_path, (int) pid, (int) pid);
            return 0;
        }
        sock_owner = getpid();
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
            perror("termios ssh-agent: accept");
            break;
        }
        pid_t pid = fork();
        if (pid == 0) {
            signal(SIGTERM, SIG_DFL);
            signal(SIGINT, SIG_DFL);
            signal(SIGHUP, SIG_DFL);
            close(lfd);
            serve_client(client);
            _exit(0);
        }
        close(client);
    }
    cleanup();
    return 1;
}
