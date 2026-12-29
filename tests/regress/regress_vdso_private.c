// The vDSO is the process's own copy-on-write mapping, as on Linux. A process
// that makes it writable and stores into it changes only its own copy (and a
// forked child's): a process started afterwards sees the original bytes, and
// signals are delivered and return in both. Taking its access away and giving
// it back (PROT_NONE, then PROT_READ or PROT_EXEC) leaves the runtime working.
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

// The [vdso] range from /proc/self/maps, or one page at AT_SYSINFO_EHDR
// (which iSH leaves 0: its vDSO only serves the signal return).
static int find_vdso(unsigned char **start, size_t *len) {
    FILE *maps = fopen("/proc/self/maps", "r");
    if (maps != NULL) {
        char line[512];
        int found = 0;
        while (!found && fgets(line, sizeof(line), maps) != NULL) {
            unsigned long lo, hi;
            if (strstr(line, "[vdso]") != NULL && sscanf(line, "%lx-%lx", &lo, &hi) == 2) {
                *start = (unsigned char *) lo;
                *len = hi - lo;
                found = 1;
            }
        }
        fclose(maps);
        if (found)
            return 0;
    }
    unsigned long ehdr = getauxval(AT_SYSINFO_EHDR);
    if (ehdr == 0)
        return -1;
    *start = (unsigned char *) ehdr;
    *len = (size_t) sysconf(_SC_PAGESIZE);
    return 0;
}

static volatile sig_atomic_t handled;
static void on_usr1(int sig) {
    (void) sig;
    handled++;
}

// A signal is delivered, its handler runs and returns through the vDSO.
static int signal_round_trip(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_usr1;
    if (sigaction(SIGUSR1, &sa, NULL) < 0)
        return 0;
    int before = handled;
    for (int i = 0; i < 3; i++)
        raise(SIGUSR1);
    return handled == before + 3;
}

static size_t page_size;

// Stride through the vDSO: the first byte of each page.
static void sample(const unsigned char *vdso, size_t len, unsigned char *out) {
    for (size_t off = 0, i = 0; off < len; off += page_size, i++)
        out[i] = vdso[off];
}

static int run_self(const char *self, const char *mode, const char *arg) {
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        execl(self, self, mode, arg, (char *) NULL);
        _exit(127);
    }
    int status;
    if (waitpid(pid, &status, 0) != pid)
        return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static void to_hex(const unsigned char *bytes, size_t n, char *out) {
    for (size_t i = 0; i < n; i++)
        sprintf(out + 2 * i, "%02x", bytes[i]);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    page_size = (size_t) sysconf(_SC_PAGESIZE);
    unsigned char *vdso;
    size_t len;
    if (find_vdso(&vdso, &len) < 0) {
        check(0, "the process has a vDSO ([vdso] in /proc/self/maps)");
        puts("vdso-private: 1 failure(s)");
        return 1;
    }
    size_t pages = (len + page_size - 1) / page_size;
    unsigned char original[64], now[64];
    if (pages > sizeof(original))
        pages = sizeof(original);
    len = pages * page_size;

    // A new process: its vDSO holds the bytes the parent recorded before it
    // wrote its own (argv[2], in hex), and its signals work.
    if (argc == 3 && strcmp(argv[1], "fresh") == 0) {
        char hex[2 * sizeof(now) + 1];
        sample(vdso, len, now);
        to_hex(now, pages, hex);
        check(strcmp(hex, argv[2]) == 0, "a process started afterwards sees the original vDSO bytes");
        check(signal_round_trip(), "signals are delivered and return in it");
        return failures != 0;
    }
    // A new process takes its vDSO's access away and gives it back; its
    // contents are still the original ones (argv[2]).
    if (argc == 3 && strcmp(argv[1], "protect") == 0) {
        check(mprotect(vdso, len, PROT_NONE) == 0, "mprotect(vDSO, PROT_NONE)");
        check(mprotect(vdso, len, PROT_READ) == 0, "then PROT_READ");
        check(mprotect(vdso, len, PROT_NONE) == 0, "PROT_NONE again");
        check(mprotect(vdso, len, PROT_EXEC) == 0, "then PROT_EXEC");
        check(mprotect(vdso, len, PROT_READ | PROT_EXEC) == 0, "then PROT_READ|PROT_EXEC");
        char hex[2 * sizeof(now) + 1];
        sample(vdso, len, now);
        to_hex(now, pages, hex);
        check(strcmp(hex, argv[2]) == 0, "its contents are unchanged");
        check(signal_round_trip(), "signals are delivered and return in it");
        return failures != 0;
    }

    // A new process makes its vDSO writable and stores into it (argv[2]: the
    // original bytes, in hex).
    if (argc == 3 && strcmp(argv[1], "writer") == 0) {
        const char *self = argv[0], *hex = argv[2];
        for (size_t i = 0; i < pages; i++)
            sscanf(hex + 2 * i, "%2hhx", &original[i]);
        // Writable, then written: the first byte of each page.
        if (mprotect(vdso, len, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
            printf("  FAIL  mprotect of the vDSO to read-write (errno %d)\n", errno);
            failures++;
        } else {
            for (size_t i = 0; i < pages; i++)
                vdso[i * page_size] = (unsigned char) ~original[i];
            sample(vdso, len, now);
            int written = 1;
            for (size_t i = 0; i < pages; i++)
                written &= now[i] == (unsigned char) ~original[i];
            check(written, "stores into the writable vDSO read back here");

            pid_t pid = fork();
            if (pid == 0)
                _exit(vdso[0] == (unsigned char) ~original[0] ? 0 : 1);
            int status = -1;
            check(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
                "a forked child sees this process's copy");

            check(run_self(self, "fresh", hex) == 0, "a process started afterwards sees the original vDSO bytes");

            // The first page holds the ELF header, not code: it stays changed.
            // The others are put back, since they may hold the signal return.
            for (size_t i = 1; i < pages; i++)
                vdso[i * page_size] = original[i];
            check(mprotect(vdso, len, PROT_READ | PROT_EXEC) == 0, "the vDSO is made read-execute again");
            check(signal_round_trip(), "signals are delivered and return here after the write");
            check(vdso[0] == (unsigned char) ~original[0], "the written byte stays in this process's copy");
        }
        return failures != 0;
    }

    const char *self = argv[0];
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts); // the C library may look up the vDSO once
    check(signal_round_trip(), "signals are delivered and return");
    sample(vdso, len, original);
    char hex[2 * sizeof(original) + 1];
    to_hex(original, pages, hex);
    check(run_self(self, "fresh", hex) == 0, "a new process sees the same vDSO bytes");

    // Access taken away and given back in another process, then here: every
    // process after it still runs.
    check(run_self(self, "protect", hex) == 0, "a process can take the vDSO's access away and give it back");
    check(run_self(self, "fresh", hex) == 0, "a process started after that runs, with the original vDSO");

    // Written by a process that has not forked since its exec (a fork
    // marks every page copy-on-write in both processes).
    check(run_self(self, "writer", hex) == 0, "a process can write its vDSO");
    check(run_self(self, "fresh", hex) == 0, "a process started after the writer sees the original vDSO bytes");

    check(mprotect(vdso, len, PROT_NONE) == 0 && mprotect(vdso, len, PROT_READ | PROT_EXEC) == 0,
        "this process can take the vDSO's access away and give it back");
    check(signal_round_trip(), "signals are delivered and return after that");
    check(run_self(self, "protect", hex) == 0, "another process can do the same");
    check(run_self(self, "fresh", hex) == 0, "a process started last sees the original vDSO bytes");

    printf("vdso-private: %d failure(s)\n", failures);
    return failures != 0;
}
