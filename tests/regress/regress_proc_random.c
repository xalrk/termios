// /proc/sys/kernel/random/boot_id is one random UUID for the life of the
// system, the same in every process; /proc/sys/kernel/random/uuid is a new
// one at each open. Both are 36 lower-case characters and a newline. systemd
// tools, journal readers and some installers read them; the emulator had
// neither file.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
    if (!ok)
        failures++;
}

#define DIR_PATH "/proc/sys/kernel/random"

// Reads the file into buf (at most 63 bytes); returns the length or -errno.
static int slurp(const char *name, char buf[64]) {
    char path[128];
    snprintf(path, sizeof(path), DIR_PATH "/%s", name);
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -errno;
    int n = 0, r;
    while (n < 63 && (r = read(fd, buf + n, 63 - n)) > 0)
        n += r;
    close(fd);
    buf[n] = '\0';
    return n;
}

static int is_uuid(const char *s) {
    if (strlen(s) != 37 || s[36] != '\n')
        return 0;
    for (int i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-')
                return 0;
        } else if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) {
            return 0;
        }
    }
    return 1;
}

static void shape(const char *name, const char *text, int n) {
    char what[160];
    snprintf(what, sizeof(what), "%s reads as a lower-case UUID and a newline (%d bytes: %.36s)", name, n,
        n < 0 ? strerror(-n) : text);
    check(n > 0 && is_uuid(text), what);
}

int main(void) {
    char boot1[64], boot2[64], uuid1[64], uuid2[64];
    int n = slurp("boot_id", boot1);
    shape("boot_id", boot1, n);
    n = slurp("boot_id", boot2);
    check(n > 0 && strcmp(boot1, boot2) == 0, "boot_id reads the same twice");
    n = slurp("uuid", uuid1);
    shape("uuid", uuid1, n);
    n = slurp("uuid", uuid2);
    shape("uuid (second read)", uuid2, n);
    check(strcmp(uuid1, uuid2) != 0, "uuid differs between reads");
    check(strcmp(uuid1, boot1) != 0, "uuid differs from boot_id");

    int p[2];
    if (pipe(p) != 0)
        return 1;
    pid_t pid = fork();
    if (pid == 0) {
        char b[64];
        int len = slurp("boot_id", b);
        if (len > 0 && write(p[1], b, len) != len)
            _exit(1);
        _exit(0);
    }
    close(p[1]);
    char child[64] = "";
    int got = read(p[0], child, 63);
    child[got > 0 ? got : 0] = '\0';
    waitpid(pid, NULL, 0);
    close(p[0]);
    check(strcmp(child, boot1) == 0, "a child process reads the same boot_id");

    struct stat st;
    check(stat(DIR_PATH "/boot_id", &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0444,
        "boot_id is a regular file, mode 0444");
    check(stat(DIR_PATH "/uuid", &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0444,
        "uuid is a regular file, mode 0444");
    int seen = 0;
    DIR *d = opendir(DIR_PATH);
    struct dirent *e;
    while (d != NULL && (e = readdir(d)) != NULL)
        seen |= (strcmp(e->d_name, "boot_id") == 0) | (strcmp(e->d_name, "uuid") == 0) << 1;
    if (d != NULL)
        closedir(d);
    check(seen == 3, "the directory lists boot_id and uuid");

    printf("proc-random: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
