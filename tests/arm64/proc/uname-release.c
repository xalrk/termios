// uname(2), /proc/version and /proc/sys/kernel/{osrelease,ostype,hostname}
// must agree, and the release must start with a version number. With an
// argument, the release must also end with that suffix.
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { printf("FAIL: " __VA_ARGS__); printf("\n"); failures++; } } while (0)

static int read_line(const char *path, char *buf, size_t size) {
    FILE *f = fopen(path, "r");
    if (f == NULL)
        return -1;
    char *ok = fgets(buf, (int) size, f);
    fclose(f);
    if (ok == NULL)
        return -1;
    buf[strcspn(buf, "\n")] = '\0';
    return 0;
}

int main(int argc, char **argv) {
    struct utsname u;
    if (uname(&u) != 0) {
        perror("uname");
        return 1;
    }
    printf("release %s\n", u.release);
    unsigned a, b, c;
    CHECK(sscanf(u.release, "%u.%u.%u", &a, &b, &c) == 3, "release %s does not start with x.y.z", u.release);
    if (argc > 1) {
        size_t n = strlen(u.release), m = strlen(argv[1]);
        CHECK(n >= m && strcmp(u.release + n - m, argv[1]) == 0, "release %s does not end with %s", u.release, argv[1]);
    }
    CHECK(strstr(u.release, "linuxkit") == NULL, "release %s names linuxkit", u.release);

    char line[512];
    CHECK(read_line("/proc/sys/kernel/osrelease", line, sizeof(line)) == 0, "cannot read /proc/sys/kernel/osrelease");
    CHECK(strcmp(line, u.release) == 0, "osrelease %s, uname %s", line, u.release);
    CHECK(read_line("/proc/sys/kernel/ostype", line, sizeof(line)) == 0, "cannot read /proc/sys/kernel/ostype");
    CHECK(strcmp(line, u.sysname) == 0, "ostype %s, uname %s", line, u.sysname);
    CHECK(read_line("/proc/sys/kernel/hostname", line, sizeof(line)) == 0, "cannot read /proc/sys/kernel/hostname");
    CHECK(strcmp(line, u.nodename) == 0, "hostname %s, uname %s", line, u.nodename);

    // "Linux version RELEASE ..."
    CHECK(read_line("/proc/version", line, sizeof(line)) == 0, "cannot read /proc/version");
    char prefix[300];
    snprintf(prefix, sizeof(prefix), "%s version %s ", u.sysname, u.release);
    CHECK(strncmp(line, prefix, strlen(prefix)) == 0, "/proc/version is \"%s\", expected it to start with \"%s\"", line, prefix);

    // /proc/uptime to the hundredth of a second: of five reads 130 ms
    // apart, some end in other than ".00", and they move by about 0.5 s.
    double first = 0, last = 0;
    int fractional = 0;
    for (int i = 0; i < 5; i++) {
        CHECK(read_line("/proc/uptime", line, sizeof(line)) == 0, "cannot read /proc/uptime");
        char *dot = strchr(line, '.');
        if (dot != NULL && strncmp(dot, ".00", 3) != 0)
            fractional++;
        last = atof(line);
        if (i == 0)
            first = last;
        struct timespec ts = {0, 130 * 1000 * 1000};
        nanosleep(&ts, NULL);
    }
    CHECK(fractional > 0, "/proc/uptime has whole seconds only (%s)", line);
    CHECK(last - first > 0.3 && last - first < 3.0, "/proc/uptime moved by %.2f s in 0.52 s", last - first);

    if (failures)
        return 1;
    puts("uname-release-ok");
    return 0;
}
