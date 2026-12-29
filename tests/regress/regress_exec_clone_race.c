// No thread of the old program lives on into the new one, as on Linux, also
// when another thread is creating threads as the execve ends the others,
// or one of them cannot end (it waits in vfork for a child that sleeps).
// iSH let a thread made just after the execve had told the others to end
// join the process unmarked: it ran the old program on beside the new one
// (under another sighand), and the execve waited 10 s for it. A thread
// that did not end in 10 s was also left in the process.
// The race: 200 times, a child process runs three chains of threads (each
// thread creates the next and returns) and then execs this program again,
// from the main thread or from another one; the new program must be the
// only thread. The stuck thread: a thread vforks a child that sleeps; the
// new program must be the only thread, and its wait() must find the child.
// And the same stuck thread in exit_group: the process still ends.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS 200

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000};
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR) {}
}

static int thread_count(void) {
    int threads = -1;
    FILE *status = fopen("/proc/self/status", "r");
    if (status != NULL) {
        char line[256];
        while (fgets(line, sizeof(line), status))
            if (sscanf(line, "Threads: %d", &threads) == 1)
                break;
        fclose(status);
    }
    return threads;
}

static char self[4096];
static atomic_int created;
static pthread_attr_t detached;

static void *chain(void *arg) {
    (void) arg;
    atomic_fetch_add(&created, 1);
    pthread_t next;
    // Fails once the process is being ended; the chain ends with it.
    pthread_create(&next, &detached, chain, NULL);
    return NULL;
}

static void *execer(void *arg) {
    char *argv[] = {self, (char *) arg, NULL};
    execv(self, argv);
    _exit(3);
}

static void race_child(int from_thread) {
    pthread_attr_init(&detached);
    pthread_attr_setdetachstate(&detached, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&detached, 64 * 1024);
    pthread_t t;
    for (int i = 0; i < 3; i++)
        pthread_create(&t, &detached, chain, NULL);
    while (atomic_load(&created) < 30)
        sched_yield();
    if (from_thread) {
        pthread_create(&t, NULL, execer, "race-new");
        for (;;)
            pause();
    }
    execer("race-new");
}

static volatile pid_t vfork_child;

static void *vforker(void *arg) {
    (void) arg;
    pid_t pid = vfork();
    if (pid == 0) {
        vfork_child = getpid();
        // Longer than an execve waits for the threads it ends.
        sleep_ms(12000);
        _exit(0);
    }
    return NULL;
}

static void vfork_child_main(void) {
    pthread_t t;
    pthread_create(&t, NULL, vforker, NULL);
    while (vfork_child == 0)
        sched_yield();
    sleep_ms(20);
    char pid_arg[16];
    snprintf(pid_arg, sizeof(pid_arg), "%d", (int) vfork_child);
    char *argv[] = {self, "vfork-new", pid_arg, NULL};
    execv(self, argv);
    _exit(3);
}

// The new program after the vfork case: alone, and the child of the thread
// that vforked is its child now.
static int vfork_new(pid_t child) {
    int threads = thread_count();
    kill(child, SIGKILL);
    int status = 0;
    pid_t reaped = waitpid(-1, &status, 0);
    if (threads != 1 || reaped != child) {
        fprintf(stderr, "    new program: %d threads, wait() gave %d (%s), child %d\n",
                threads, (int) reaped, reaped < 0 ? strerror(errno) : "-", (int) child);
        return 1;
    }
    return 42;
}

// Runs fn in a child process; its exit status, or -1 when it did not end
// in limit_ms.
static int run_child(void (*fn)(int), int arg, long limit_ms) {
    pid_t child = fork();
    if (child == 0) {
        fn(arg);
        _exit(4);
    }
    int status = 0;
    pid_t r = 0;
    for (long waited = 0; waited < limit_ms && r == 0; waited += 5) {
        r = waitpid(child, &status, WNOHANG);
        if (r == 0)
            sleep_ms(5);
    }
    if (r == 0) {
        kill(child, SIGKILL);
        waitpid(child, &status, 0);
        printf("    the process did not end in %ld ms\n", limit_ms);
        return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static void vfork_case(int unused) {
    (void) unused;
    vfork_child_main();
}

// exit_group while a thread waits in vfork: the process ends anyway (iSH
// takes the thread out of it after a while). The vfork child's pid goes
// to the test through fd.
static void exit_vfork_case(int fd) {
    pthread_t t;
    pthread_create(&t, NULL, vforker, NULL);
    while (vfork_child == 0)
        sched_yield();
    pid_t child = vfork_child;
    if (write(fd, &child, sizeof(child)) != sizeof(child))
        _exit(5);
    sleep_ms(20);
    exit(7);
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "race-new") == 0) {
        int threads = thread_count();
        if (threads != 1)
            fprintf(stderr, "    new program: %d threads\n", threads);
        return threads == 1 ? 42 : 1;
    }
    if (argc >= 3 && strcmp(argv[1], "vfork-new") == 0)
        return vfork_new((pid_t) atoi(argv[2]));
    alarm(600);
    setvbuf(stdout, NULL, _IONBF, 0);
    if (realpath(argv[0], self) == NULL) {
        printf("realpath: %s\n", strerror(errno));
        return 2;
    }

    int bad_round = -1, bad_status = 0;
    for (int round = 0; round < ROUNDS && bad_round < 0; round++) {
        int status = run_child(race_child, round & 1, 30000);
        if (status != 42) {
            bad_round = round;
            bad_status = status;
        }
    }
    if (bad_round >= 0)
        printf("    round %d (exec from the %s thread): status %d\n", bad_round,
                bad_round & 1 ? "other" : "main", bad_status);
    check(bad_round < 0, "exec while threads create threads: the new program runs alone");

    int status = run_child(vfork_case, 0, 30000);
    if (status != 42)
        printf("    status %d\n", status);
    check(status == 42, "exec while a thread waits in vfork: the new program runs alone and waits for the child");

    int fds[2];
    if (pipe(fds) != 0) {
        check(0, "pipe");
    } else {
        status = run_child(exit_vfork_case, fds[1], 30000);
        close(fds[1]);
        pid_t child = 0;
        if (read(fds[0], &child, sizeof(child)) == sizeof(child) && child > 0)
            kill(child, SIGKILL);
        close(fds[0]);
        if (status != 7)
            printf("    status %d\n", status);
        check(status == 7, "exit while a thread waits in vfork: the process ends");
    }

    printf("exec-clone-race: %d failure(s)\n", failures);
    return failures != 0;
}
