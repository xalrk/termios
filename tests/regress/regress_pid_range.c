// Process ids past the last one iSH gives out (32768) name nothing: kill,
// kill of a process group, setpgid, sigqueue, pthread_sigqueue's system
// call and the CPU-time clocks of such a process or thread fail as Linux
// fails them for an id that is not in use. iSH looked up id 32769 one entry
// past the end of its table of ids. Natively, a check whose id is in use on
// the host is skipped.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

// Whether a host process or thread has this id, or a process group this id.
static int id_in_use(pid_t id) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d", (int) id);
    if (access(path, F_OK) == 0)
        return 1;
    DIR *dir = opendir("/proc");
    if (dir == NULL)
        return 0;
    struct dirent *entry;
    int used = 0;
    while (!used && (entry = readdir(dir)) != NULL) {
        int pid = atoi(entry->d_name);
        if (pid > 0 && getpgid(pid) == id)
            used = 1;
    }
    closedir(dir);
    return used;
}

static void expect(long ret, int err, const char *what) {
    char line[160];
    if (ret == -1 && errno == err) {
        snprintf(line, sizeof(line), "%s: %s", what, strerror(err));
        check(1, line);
    } else {
        snprintf(line, sizeof(line), "%s: %s expected, got %ld (%s)", what, strerror(err), ret,
                ret == -1 ? strerror(errno) : "-");
        check(0, line);
    }
}

#define CPUCLOCK_SCHED 2
#define CPUCLOCK_PERTHREAD 4
static clockid_t cpu_clock(pid_t id, int thread) {
    return (clockid_t) (((unsigned) ~id << 3) | (thread ? CPUCLOCK_PERTHREAD : 0) | CPUCLOCK_SCHED);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    static const pid_t ids[] = {32769, 32770, 65535};
    for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        pid_t id = ids[i];
        char what[96];
        if (id_in_use(id)) {
            printf("  skip  id %d is in use here\n", (int) id);
            continue;
        }
        snprintf(what, sizeof(what), "kill(%d, 0)", (int) id);
        expect(kill(id, 0), ESRCH, what);
        snprintf(what, sizeof(what), "kill(-%d, 0)", (int) id);
        expect(kill(-id, 0), ESRCH, what);
        snprintf(what, sizeof(what), "setpgid(0, %d)", (int) id);
        expect(setpgid(0, id), EPERM, what);
        snprintf(what, sizeof(what), "sigqueue(%d)", (int) id);
        expect(sigqueue(id, SIGUSR1, (union sigval) {.sival_int = 1}), ESRCH, what);
        siginfo_t info;
        memset(&info, 0, sizeof(info));
        info.si_signo = SIGUSR1;
        info.si_code = SI_QUEUE;
        info.si_pid = getpid();
        info.si_uid = getuid();
        snprintf(what, sizeof(what), "rt_tgsigqueueinfo(%d, %d)", (int) id, (int) id);
        expect(syscall(SYS_rt_tgsigqueueinfo, id, id, SIGUSR1, &info), ESRCH, what);
        snprintf(what, sizeof(what), "rt_tgsigqueueinfo(own process, %d)", (int) id);
        expect(syscall(SYS_rt_tgsigqueueinfo, getpid(), id, SIGUSR1, &info), ESRCH, what);
        struct timespec ts;
        snprintf(what, sizeof(what), "clock_gettime(CPU clock of process %d)", (int) id);
        expect(clock_gettime(cpu_clock(id, 0), &ts), EINVAL, what);
        snprintf(what, sizeof(what), "clock_gettime(CPU clock of thread %d)", (int) id);
        expect(clock_gettime(cpu_clock(id, 1), &ts), EINVAL, what);
        snprintf(what, sizeof(what), "clock_getres(CPU clock of process %d)", (int) id);
        expect(clock_getres(cpu_clock(id, 0), &ts), EINVAL, what);
    }
    printf("pid-range: %d failure(s)\n", failures);
    return failures != 0;
}
