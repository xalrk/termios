// /proc for a process with threads, as Linux shows it.
//   /proc/PID/task has a directory for every thread, with a stat and a
//   status of its own: the thread's id, its own CPU time. iSH had one entry,
//   a link to /proc/PID (top -H, ps -L, debuggers and Node read these).
//   /proc/PID/stat gives the start time (field 22) in clock ticks since
//   boot. iSH gave 0, so ps showed every process as started at boot.
//   /proc/PID stays readable while the first thread has ended and others
//   run. iSH gave ESRCH, so ps and pgrep lost the process.
//   /proc lists processes only; a thread's id is found by name. iSH listed
//   every thread, and ps showed each as a process.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static pid_t gettid_(void) {
    return (pid_t) syscall(SYS_gettid);
}

static int read_file(const char *path, char *buf, size_t size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return -errno;
    ssize_t n = read(fd, buf, size - 1);
    int err = errno;
    close(fd);
    if (n < 0)
        return -err;
    buf[n] = '\0';
    return (int) n;
}

// Field n (1-based) of a stat line; the name in parentheses is field 2.
static unsigned long long stat_field(const char *stat, int n) {
    const char *p = strrchr(stat, ')');
    if (p == NULL || n < 3)
        return 0;
    p += 2;
    for (int i = 3; i < n; i++) {
        p = strchr(p, ' ');
        if (p == NULL)
            return 0;
        p++;
    }
    return strtoull(p, NULL, 10);
}

static double cpu_thread_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

#define THREADS 3
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int ready;
static int done;
static pid_t tids[THREADS];

static void *worker(void *arg) {
    long i = (long) arg;
    tids[i] = gettid_();
    if (i == 0) {
        // The first worker uses 0.3 s of CPU time.
        volatile unsigned long x = 0;
        double start = cpu_thread_s();
        while (cpu_thread_s() - start < 0.3)
            x++;
    }
    pthread_mutex_lock(&mutex);
    ready++;
    pthread_cond_broadcast(&cond);
    while (!done)
        pthread_cond_wait(&cond, &mutex);
    pthread_mutex_unlock(&mutex);
    return NULL;
}

static int in_list(pid_t *list, int n, pid_t id) {
    for (int i = 0; i < n; i++) {
        if (list[i] == id)
            return 1;
    }
    return 0;
}

// The thread ids /proc/PID/task lists.
static int task_ids(pid_t pid, pid_t *out, int max) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/task", (int) pid);
    DIR *dir = opendir(path);
    if (dir == NULL)
        return -1;
    int n = 0;
    struct dirent *d;
    while ((d = readdir(dir)) != NULL) {
        if (d->d_name[0] < '0' || d->d_name[0] > '9')
            continue;
        if (n < max)
            out[n] = (pid_t) atoi(d->d_name);
        n++;
    }
    closedir(dir);
    return n;
}

static void threads_listed(void) {
    pthread_t threads[THREADS];
    for (long i = 0; i < THREADS; i++)
        pthread_create(&threads[i], NULL, worker, (void *) i);
    pthread_mutex_lock(&mutex);
    while (ready < THREADS)
        pthread_cond_wait(&cond, &mutex);
    pthread_mutex_unlock(&mutex);

    pid_t pid = getpid();
    pid_t listed[16];
    int n = task_ids(pid, listed, 16);
    char what[200];
    snprintf(what, sizeof(what), "/proc/self/task lists %d entries (4 threads)", n);
    check(n == THREADS + 1, what);
    int all = in_list(listed, n, pid);
    for (int i = 0; i < THREADS; i++)
        all &= in_list(listed, n, tids[i]);
    check(all, "the main thread and every other one, by thread id");

    char path[96], buf[4096];
    int stat_ok = 1, status_ok = 1;
    unsigned long long busy_ticks = 0, idle_ticks = ~0ull;
    for (int i = 0; i < THREADS; i++) {
        snprintf(path, sizeof(path), "/proc/%d/task/%d/stat", (int) pid, (int) tids[i]);
        char prefix[32];
        snprintf(prefix, sizeof(prefix), "%d (", (int) tids[i]);
        if (read_file(path, buf, sizeof(buf)) <= 0 || strncmp(buf, prefix, strlen(prefix)) != 0) {
            stat_ok = 0;
            continue;
        }
        unsigned long long ticks = stat_field(buf, 14) + stat_field(buf, 15);
        if (i == 0)
            busy_ticks = ticks;
        else if (ticks < idle_ticks)
            idle_ticks = ticks;
        snprintf(path, sizeof(path), "/proc/%d/task/%d/status", (int) pid, (int) tids[i]);
        char pid_line[32], tgid_line[32];
        snprintf(pid_line, sizeof(pid_line), "\nPid:\t%d\n", (int) tids[i]);
        snprintf(tgid_line, sizeof(tgid_line), "\nTgid:\t%d\n", (int) pid);
        if (read_file(path, buf, sizeof(buf)) <= 0 || strstr(buf, pid_line) == NULL ||
                strstr(buf, tgid_line) == NULL)
            status_ok = 0;
    }
    check(stat_ok, "each task/TID/stat starts with the thread's id");
    check(status_ok, "each task/TID/status has the thread's Pid and the process's Tgid");
    snprintf(what, sizeof(what), "a thread's stat has its own CPU time (busy %llu ticks, idle %llu)",
             busy_ticks, idle_ticks);
    check(busy_ticks >= 20 && idle_ticks < 10, what);

    pthread_mutex_lock(&mutex);
    done = 1;
    pthread_cond_broadcast(&cond);
    pthread_mutex_unlock(&mutex);
    for (int i = 0; i < THREADS; i++)
        pthread_join(threads[i], NULL);
    n = task_ids(pid, listed, 16);
    snprintf(what, sizeof(what), "once they are joined, one entry is left (%d)", n);
    check(n == 1 && listed[0] == pid, what);
}

// /proc lists processes, not threads; /proc/TID is still there by name.
static void root_listing(void) {
    pthread_t thread;
    ready = 0;
    done = 0;
    pthread_create(&thread, NULL, worker, (void *) 1L);
    pthread_mutex_lock(&mutex);
    while (ready < 1)
        pthread_cond_wait(&cond, &mutex);
    pthread_mutex_unlock(&mutex);
    int self_listed = 0, thread_listed = 0;
    DIR *dir = opendir("/proc");
    struct dirent *d;
    while (dir != NULL && (d = readdir(dir)) != NULL) {
        if (atoi(d->d_name) == getpid())
            self_listed = 1;
        if (atoi(d->d_name) == tids[1])
            thread_listed = 1;
    }
    if (dir != NULL)
        closedir(dir);
    check(self_listed, "/proc lists this process");
    check(!thread_listed, "but not the id of its other thread");
    char path[64], buf[4096], prefix[32];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int) tids[1]);
    snprintf(prefix, sizeof(prefix), "%d (", (int) tids[1]);
    check(read_file(path, buf, sizeof(buf)) > 0 && strncmp(buf, prefix, strlen(prefix)) == 0,
          "which /proc/TID/stat still finds");
    pthread_mutex_lock(&mutex);
    done = 1;
    pthread_cond_broadcast(&cond);
    pthread_mutex_unlock(&mutex);
    pthread_join(thread, NULL);
}

static void start_time(void) {
    char buf[4096];
    double uptime = 0;
    if (read_file("/proc/uptime", buf, sizeof(buf)) > 0)
        uptime = atof(buf);
    pid_t child = fork();
    if (child == 0) {
        pause();
        _exit(0);
    }
    usleep(100 * 1000);
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int) child);
    unsigned long long start = 0;
    if (read_file(path, buf, sizeof(buf)) > 0)
        start = stat_field(buf, 22);
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);
    double start_s = start / (double) sysconf(_SC_CLK_TCK);
    char what[160];
    snprintf(what, sizeof(what), "a child's start time is when it was made (%.2f s after boot, uptime %.2f s)",
             start_s, uptime);
    check(start > 0 && start_s >= uptime - 1 && start_s <= uptime + 2, what);
    unsigned long long self_start = 0;
    if (read_file("/proc/self/stat", buf, sizeof(buf)) > 0)
        self_start = stat_field(buf, 22);
    check(self_start > 0 && self_start <= start, "this process started before it");
}

// Child: the first thread ends; the other reads /proc/PID and reports
// through the pipe.
static int report_fd;
static void *after_leader(void *arg) {
    pid_t pid = (pid_t) (long) arg;
    usleep(300 * 1000);
    char path[64], buf[4096];
    int result = 0;
    snprintf(path, sizeof(path), "/proc/%d/stat", (int) pid);
    char prefix[32];
    snprintf(prefix, sizeof(prefix), "%d (", (int) pid);
    if (read_file(path, buf, sizeof(buf)) > 0 && strncmp(buf, prefix, strlen(prefix)) == 0)
        result |= 1;
    snprintf(path, sizeof(path), "/proc/%d/status", (int) pid);
    char tgid_line[32];
    snprintf(tgid_line, sizeof(tgid_line), "\nTgid:\t%d\n", (int) pid);
    if (read_file(path, buf, sizeof(buf)) > 0 && strstr(buf, tgid_line) != NULL)
        result |= 2;
    pid_t listed[16];
    int n = task_ids(pid, listed, 16);
    if (n >= 1 && in_list(listed, n, gettid_()))
        result |= 4;
    if (write(report_fd, &result, sizeof(result)) != sizeof(result))
        _exit(3);
    _exit(0);
}

static void leader_ended(void) {
    int p[2];
    if (pipe(p) < 0)
        exit(2);
    pid_t child = fork();
    if (child == 0) {
        close(p[0]);
        report_fd = p[1];
        pthread_t thread;
        pthread_create(&thread, NULL, after_leader, (void *) (long) getpid());
        pthread_exit(NULL);
    }
    close(p[1]);
    int result = -1;
    ssize_t n = read(p[0], &result, sizeof(result));
    close(p[0]);
    waitpid(child, NULL, 0);
    check(n == sizeof(result) && (result & 1), "first thread ended: /proc/PID/stat reads, with the process id");
    check(n == sizeof(result) && (result & 2), "and /proc/PID/status, with its Tgid");
    check(n == sizeof(result) && (result & 4), "and /proc/PID/task lists the thread still running");
}

// One part, named by the argument: task, start, leader or root.
int main(int argc, char **argv) {
    alarm(60);
    setvbuf(stdout, NULL, _IONBF, 0);
    const char *part = argc > 1 ? argv[1] : "";
    if (strcmp(part, "task") == 0)
        threads_listed();
    else if (strcmp(part, "start") == 0)
        start_time();
    else if (strcmp(part, "leader") == 0)
        leader_ended();
    else if (strcmp(part, "root") == 0)
        root_listing();
    else
        failures = 1;
    printf("proc-threads %s: %d failure(s)\n", part, failures);
    return failures != 0;
}
