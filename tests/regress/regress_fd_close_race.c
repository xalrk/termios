// A descriptor closed by one thread while another is using it, as Linux
// allows: the call in progress keeps the open file until it returns. The
// emulator used to look descriptors up without a reference, so a close freed
// the object under the call (seen only under AddressSanitizer, or as a crash).
//   accept   blocked in accept while another thread closes the socket: it
//            stays blocked until a signal, then the socket is gone (a connect
//            is refused), so the open file is not kept for ever
//   recv     blocked in recv on one end of a pair while another thread closes
//            it: data written to the other end still arrives
//   getdents, mmap, fstat  in a loop while another thread closes the
//            descriptor and puts a new file at the same number
//   chdir    relative stat in one thread while another changes directory
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    fflush(stdout);
    if (!ok)
        failures++;
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void on_usr1(int sig) {
    (void) sig;
}

static void msleep(int ms) {
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}

// --- accept ---
// Each blocking case starts its call in a thread, waits until the thread is
// about to make it and a little longer, then closes. On a slow machine the
// close can still come first (the call then fails with EBADF, correctly): the
// round is run again, up to three times.
static int listener;
static atomic_int accept_result, accept_errno, accept_done, accept_started;
static void *acceptor(void *arg) {
    (void) arg;
    atomic_store(&accept_started, 1);
    int r = accept(listener, NULL, NULL);
    atomic_store(&accept_errno, r < 0 ? errno : 0);
    atomic_store(&accept_result, r);
    atomic_store(&accept_done, 1);
    return NULL;
}

static void wait_started(atomic_int *started) {
    for (int i = 0; i < 500 && !atomic_load(started); i++)
        msleep(10);
    msleep(500);
}

// 1: checked, 0: the close came before the call, run again
static int accept_round(int last) {
    listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(a);
    if (listener < 0 || bind(listener, (void *) &a, sizeof(a)) != 0 || listen(listener, 4) != 0 ||
            getsockname(listener, (void *) &a, &len) != 0) {
        check(0, "accept: set up a listener");
        return 1;
    }
    atomic_store(&accept_done, 0);
    atomic_store(&accept_started, 0);
    pthread_t t;
    pthread_create(&t, NULL, acceptor, NULL);
    wait_started(&accept_started);
    check(close(listener) == 0, "accept: close the listening socket from another thread");
    msleep(300);
    if (!last && atomic_load(&accept_done) && atomic_load(&accept_errno) == EBADF) {
        printf("  note: the close came before accept; again\n");
        pthread_join(t, NULL);
        return 0;
    }
    // As on Linux, the blocked accept is not woken by the close.
    check(!atomic_load(&accept_done), "accept: still blocked after the close");
    pthread_kill(t, SIGUSR1);
    for (int i = 0; i < 100 && !atomic_load(&accept_done); i++)
        msleep(20);
    check(atomic_load(&accept_done) && atomic_load(&accept_result) < 0 && atomic_load(&accept_errno) == EINTR,
        "accept: a signal ends it with EINTR");
    if (!atomic_load(&accept_done)) {
        printf("  accept is still blocked; giving up\n");
        exit(1);
    }
    pthread_join(t, NULL);
    // The last reference went with the call: nothing listens on the port.
    int c = socket(AF_INET, SOCK_STREAM, 0);
    errno = 0;
    check(connect(c, (void *) &a, sizeof(a)) != 0 && errno == ECONNREFUSED,
        "accept: the socket is closed once the call returns");
    close(c);
    return 1;
}

static void t_accept(void) {
    for (int i = 0; i < 3 && !accept_round(i == 2); i++)
        ;
}

// --- recv ---
static int pair[2];
static char recv_buf[16];
static atomic_long recv_result;
static atomic_int recv_errno, recv_started;
static void *receiver(void *arg) {
    (void) arg;
    atomic_store(&recv_started, 1);
    long r = recv(pair[0], recv_buf, sizeof(recv_buf), 0);
    atomic_store(&recv_errno, r < 0 ? errno : 0);
    atomic_store(&recv_result, r);
    return NULL;
}

static int recv_round(int last) {
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
        check(0, "recv: socketpair");
        return 1;
    }
    atomic_store(&recv_result, -2);
    atomic_store(&recv_started, 0);
    pthread_t t;
    pthread_create(&t, NULL, receiver, NULL);
    wait_started(&recv_started);
    check(close(pair[0]) == 0, "recv: close the receiving end from another thread");
    msleep(100);
    if (!last && atomic_load(&recv_result) == -1 && atomic_load(&recv_errno) == EBADF) {
        printf("  note: the close came before recv; again\n");
        pthread_join(t, NULL);
        close(pair[1]);
        return 0;
    }
    check(write(pair[1], "hello", 5) == 5, "recv: write to the other end");
    pthread_join(t, NULL);
    check(atomic_load(&recv_result) == 5 && memcmp(recv_buf, "hello", 5) == 0,
        "recv: the blocked call still gets the data");
    close(pair[1]);
    return 1;
}

static void t_recv(void) {
    for (int i = 0; i < 3 && !recv_round(i == 2); i++)
        ;
}

// --- close while in use ---
static atomic_int stop;
static int target;
static const char *file_path = "/tmp/regress_fd_close_race.file";
static const char *dir_path = "/tmp/regress_fd_close_race.dir";

static void *closer(void *arg) {
    const char *path = arg;
    int flags = O_RDONLY | (path == dir_path ? O_DIRECTORY : 0);
    while (!atomic_load(&stop)) {
        // close the number in use and put a new open file there
        close(target);
        int n = open(path, flags);
        if (n >= 0 && n != target) {
            dup2(n, target);
            close(n);
        }
    }
    return NULL;
}

static void race(const char *what, const char *path, int kind) {
    target = open(path, O_RDONLY | (kind == 0 ? O_DIRECTORY : 0));
    atomic_store(&stop, 0);
    pthread_t t;
    pthread_create(&t, NULL, closer, (void *) path);
    long calls = 0, odd = 0;
    double end = now() + 2;
    char buf[1024];
    struct stat st;
    while (now() < end) {
        long r = 0;
        if (kind == 0) {
            r = syscall(SYS_getdents64, target, buf, sizeof(buf));
            if (r < 0 && errno != EBADF)
                odd++;
        } else if (kind == 1) {
            void *p = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, target, 0);
            if (p != MAP_FAILED)
                munmap(p, 4096);
            else if (errno != EBADF)
                odd++;
        } else {
            r = fstat(target, &st);
            if (r == 0 && lseek(target, 0, SEEK_SET) < 0 && errno != EBADF)
                odd++;
            if (fcntl(target, F_GETFL) < 0 && errno != EBADF)
                odd++;
        }
        calls++;
    }
    atomic_store(&stop, 1);
    pthread_join(t, NULL);
    close(target);
    char msg[160];
    snprintf(msg, sizeof(msg), "%s: %ld calls while another thread closes, %ld unexpected errors", what, calls, odd);
    check(calls > 0 && odd == 0, msg);
}

// --- chdir ---
static void *chdirer(void *arg) {
    (void) arg;
    while (!atomic_load(&stop)) {
        chdir("/tmp/regress_fd_close_race.dir");
        chdir("/tmp");
    }
    return NULL;
}

static void t_chdir(void) {
    atomic_store(&stop, 0);
    pthread_t t;
    pthread_create(&t, NULL, chdirer, NULL);
    long calls = 0, odd = 0;
    double end = now() + 2;
    struct stat st;
    while (now() < end) {
        if (stat("regress_fd_close_race.file", &st) != 0 && stat("../regress_fd_close_race.file", &st) != 0 &&
                errno != ENOENT)
            odd++;
        calls++;
    }
    atomic_store(&stop, 1);
    pthread_join(t, NULL);
    chdir("/");
    char msg[160];
    snprintf(msg, sizeof(msg), "chdir: %ld relative stats while another thread changes directory, %ld unexpected errors",
        calls, odd);
    check(calls > 0 && odd == 0, msg);
}

int main(int argc, char **argv) {
    struct sigaction sa = {.sa_handler = on_usr1};
    sigaction(SIGUSR1, &sa, NULL); // no SA_RESTART: a blocked call ends with EINTR
    int f = open(file_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    char page[4096] = "data";
    write(f, page, sizeof(page));
    close(f);
    mkdir(dir_path, 0755);
    char name[300];
    for (int i = 0; i < 40; i++) {
        snprintf(name, sizeof(name), "%s/entry-%02d", dir_path, i);
        close(open(name, O_WRONLY | O_CREAT, 0644));
    }

    // With an argument, only that case (accept, recv, getdents, mmap, fstat, chdir).
    const char *only = argc > 1 ? argv[1] : NULL;
#define RUN(name) (only == NULL || strcmp(only, name) == 0)
    if (RUN("accept"))
        t_accept();
    if (RUN("recv"))
        t_recv();
    if (RUN("getdents"))
        race("getdents", dir_path, 0);
    if (RUN("mmap"))
        race("mmap", file_path, 1);
    if (RUN("fstat"))
        race("fstat, lseek, fcntl", file_path, 2);
    if (RUN("chdir"))
        t_chdir();

    for (int i = 0; i < 40; i++) {
        snprintf(name, sizeof(name), "%s/entry-%02d", dir_path, i);
        unlink(name);
    }
    rmdir(dir_path);
    unlink(file_path);
    printf("fd-close-race: %d failure(s)\n", failures);
    return failures ? 1 : 0;
}
