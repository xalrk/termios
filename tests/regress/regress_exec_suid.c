// execve copies the effective user and group ids to the saved ones, after a
// set-user-ID or set-group-ID bit has changed them: a set-user-ID program
// started by root keeps the program owner's id as its saved id. The emulator
// saved the old effective id instead, and left the saved ids alone for
// other programs. Needs root and a file system that stores owners and the
// set-ID bits; elsewhere it says so and checks nothing.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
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

// Child mode: argv = prog "ids" label ruid euid suid rgid egid sgid.
static int report(char **argv) {
    uid_t r, e, s;
    gid_t gr, ge, gs;
    getresuid(&r, &e, &s);
    getresgid(&gr, &ge, &gs);
    unsigned want[6];
    for (int i = 0; i < 6; i++)
        want[i] = strtoul(argv[3 + i], NULL, 10);
    char what[200];
    snprintf(what, sizeof(what), "%s: uids %u %u %u, gids %u %u %u (want %u %u %u, %u %u %u)", argv[2],
        r, e, s, gr, ge, gs, want[0], want[1], want[2], want[3], want[4], want[5]);
    check(r == want[0] && e == want[1] && s == want[2] && gr == want[3] && ge == want[4] && gs == want[5], what);
    return failures;
}

static char self[256];

// Runs self with the given ids before the exec; the child checks the ids
// it ends up with.
static void run(const char *prog, const char *label, uid_t ru, uid_t eu, uid_t su, gid_t rg, gid_t eg, gid_t sg,
        const char *const want[6]) {
    pid_t pid = fork();
    if (pid == 0) {
        if (setresgid(rg, eg, sg) != 0 || setresuid(ru, eu, su) != 0) {
            printf("  FAIL  %s: setresuid/setresgid: %s\n", label, strerror(errno));
            _exit(1);
        }
        char *args[] = {(char *) prog, "ids", (char *) label, (char *) want[0], (char *) want[1], (char *) want[2],
            (char *) want[3], (char *) want[4], (char *) want[5], NULL};
        execv(prog, args);
        printf("  FAIL  %s: exec %s: %s\n", label, prog, strerror(errno));
        _exit(1);
    }
    int status;
    if (waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
        check(0, "child exits normally");
        return;
    }
    failures += WEXITSTATUS(status);
}

static int copy(const char *from, const char *to) {
    int in = open(from, O_RDONLY), out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (in < 0 || out < 0)
        return -1;
    char buf[65536];
    ssize_t n;
    while ((n = read(in, buf, sizeof(buf))) > 0)
        if (write(out, buf, n) != n)
            return -1;
    close(in);
    return close(out);
}

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "ids") == 0)
        return report(argv) ? 1 : 0;
    ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
    if (n <= 0)
        snprintf(self, sizeof(self), "%s", argv[0]);
    else
        self[n] = '\0';
    if (geteuid() != 0) {
        printf("  skip  not root\n");
        printf("exec-suid: 0 failure(s)\n");
        return 0;
    }

    // A plain program: the saved ids become the effective ones.
    const char *const plain[6] = {"0", "0", "0", "0", "0", "0"};
    run(self, "plain program, saved ids 1234", 0, 0, 1234, 0, 0, 1234, plain);

    char prog[64];
    snprintf(prog, sizeof(prog), "/tmp/regress_exec_suid.%d", (int) getpid());
    struct stat st;
    if (copy(self, prog) != 0 || chown(prog, 1000, 2000) != 0 || chmod(prog, 06755) != 0 ||
            stat(prog, &st) != 0 || st.st_uid != 1000 || st.st_gid != 2000 || (st.st_mode & 06000) != 06000) {
        printf("  skip  this file system does not keep a set-ID program owned by 1000:2000 (%s)\n", strerror(errno));
        unlink(prog);
        printf("exec-suid: %d failure(s)\n", failures);
        return failures ? 1 : 0;
    }
    const char *const raised[6] = {"0", "1000", "1000", "0", "2000", "2000"};
    run(prog, "set-ID program run by root", 0, 0, 0, 0, 0, 0, raised);
    const char *const raised_user[6] = {"3000", "1000", "1000", "3000", "2000", "2000"};
    run(prog, "set-ID program run by 3000:3000", 3000, 3000, 3000, 3000, 3000, 3000, raised_user);
    unlink(prog);

    printf("exec-suid: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
