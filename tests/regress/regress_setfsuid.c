// setfsuid and setfsgid return the previous file system id and never fail
// with an error code: -1, or an id the caller may not take, leaves the id
// unchanged. The file system ids follow the effective ids when those change.
// The emulator had stubs that returned ENOSYS and logged every call (tmux
// calls both at every start). As root a child also checks the permission
// rule after dropping its effective ids. /proc/self/status shows the file
// system ids in the fourth column of Uid and Gid (the emulator printed the
// effective ones there).
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
    if (!ok)
        failures++;
}

static long fsuid(long id) { return syscall(SYS_setfsuid, id); }
static long fsgid(long id) { return syscall(SYS_setfsgid, id); }

static void expect(long got, long want, const char *what) {
    char line[160];
    snprintf(line, sizeof(line), "%s: %ld (want %ld)", what, got, want);
    check(got == want, line);
}

// The four ids of the "Uid:" or "Gid:" line of /proc/self/status.
static void status_ids(const char *key, long want[4], const char *what) {
    long got[4] = {-1, -1, -1, -1};
    char line[256];
    FILE *f = fopen("/proc/self/status", "r");
    while (f != NULL && fgets(line, sizeof(line), f) != NULL)
        if (strncmp(line, key, strlen(key)) == 0)
            sscanf(line + strlen(key), "%ld %ld %ld %ld", &got[0], &got[1], &got[2], &got[3]);
    if (f != NULL)
        fclose(f);
    char text[200];
    snprintf(text, sizeof(text), "%s /proc/self/status %s %ld %ld %ld %ld (want %ld %ld %ld %ld)", what, key,
        got[0], got[1], got[2], got[3], want[0], want[1], want[2], want[3]);
    check(memcmp(got, want, sizeof(got)) == 0, text);
}

static void as_user(void) {
    long euid = geteuid(), egid = getegid();
    expect(fsuid(-1), euid, "setfsuid(-1) returns the effective uid");
    expect(fsgid(-1), egid, "setfsgid(-1) returns the effective gid");
    expect(fsuid(euid + 4321), euid, "setfsuid to a foreign uid returns the old id");
    expect(fsuid(-1), euid, "... and leaves it unchanged");
    expect(fsgid(egid + 4321), egid, "setfsgid to a foreign gid returns the old id");
    expect(fsgid(-1), egid, "... and leaves it unchanged");
    expect(fsuid(euid), euid, "setfsuid to the effective uid");
    expect(fsgid(egid), egid, "setfsgid to the effective gid");
    long uid = getuid(), gid = getgid();
    status_ids("Uid:", (long[4]) {uid, euid, euid, euid}, "user:");
    status_ids("Gid:", (long[4]) {gid, egid, egid, egid}, "user:");
}

static void as_root(void) {
    expect(fsuid(-1), 0, "root: setfsuid(-1) returns 0");
    expect(fsuid(1234), 0, "root: setfsuid(1234) returns 0");
    expect(fsuid(-1), 1234, "root: the fs uid is now 1234");
    status_ids("Uid:", (long[4]) {0, 0, 0, 1234}, "root:");
    expect(fsuid(0), 1234, "root: setfsuid(0) returns 1234");
    expect(fsuid(-1), 0, "root: the fs uid is 0 again");
    expect(fsgid(-1), 0, "root: setfsgid(-1) returns 0");
    expect(fsgid(2345), 0, "root: setfsgid(2345) returns 0");
    expect(fsgid(-1), 2345, "root: the fs gid is now 2345");
    status_ids("Gid:", (long[4]) {0, 0, 0, 2345}, "root:");
    expect(fsgid(0), 2345, "root: setfsgid(0) returns 2345");

    pid_t pid = fork();
    if (pid == 0) {
        failures = 0;
        // Real and saved ids stay 0; the effective ids drop to 1000.
        check(setresgid(0, 1000, 0) == 0 && setresuid(0, 1000, 0) == 0, "child: setres[ug]id(0, 1000, 0)");
        expect(fsuid(-1), 1000, "child: the fs uid follows the effective uid");
        expect(fsgid(-1), 1000, "child: the fs gid follows the effective gid");
        expect(fsuid(4321), 1000, "child: setfsuid(4321) without privilege returns 1000");
        expect(fsuid(-1), 1000, "child: ... and leaves it unchanged");
        expect(fsgid(4321), 1000, "child: setfsgid(4321) without privilege returns 1000");
        expect(fsgid(-1), 1000, "child: ... and leaves it unchanged");
        expect(fsuid(0), 1000, "child: setfsuid to the real uid 0 is allowed");
        expect(fsuid(-1), 0, "child: the fs uid is 0");
        status_ids("Uid:", (long[4]) {0, 1000, 0, 0}, "child:");
        expect(fsgid(0), 1000, "child: setfsgid to the real gid 0 is allowed");
        expect(fsgid(-1), 0, "child: the fs gid is 0");
        _exit(failures);
    }
    int status;
    check(waitpid(pid, &status, 0) == pid && WIFEXITED(status), "child exits");
    failures += WIFEXITED(status) ? WEXITSTATUS(status) : 0;
}

int main(void) {
    if (geteuid() == 0)
        as_root();
    else
        as_user();
    printf("setfsuid: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
