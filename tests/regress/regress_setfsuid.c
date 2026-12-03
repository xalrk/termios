// setfsuid and setfsgid return the previous file system id and never fail
// with an error code: -1, or an id the caller may not take, leaves the id
// unchanged. The file system ids follow the effective ids when those change.
// The emulator had stubs that returned ENOSYS and logged every call (tmux
// calls both at every start). As root a child also checks the permission
// rule after dropping its effective ids.
#define _GNU_SOURCE
#include <stdio.h>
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
}

static void as_root(void) {
    expect(fsuid(-1), 0, "root: setfsuid(-1) returns 0");
    expect(fsuid(1234), 0, "root: setfsuid(1234) returns 0");
    expect(fsuid(-1), 1234, "root: the fs uid is now 1234");
    expect(fsuid(0), 1234, "root: setfsuid(0) returns 1234");
    expect(fsuid(-1), 0, "root: the fs uid is 0 again");
    expect(fsgid(-1), 0, "root: setfsgid(-1) returns 0");
    expect(fsgid(2345), 0, "root: setfsgid(2345) returns 0");
    expect(fsgid(-1), 2345, "root: the fs gid is now 2345");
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
