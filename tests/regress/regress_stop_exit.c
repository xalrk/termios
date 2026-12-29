// Ctrl-Z against a multithreaded process that is exiting. One thread taking
// a stop signal held the shared sighand lock and took the group lock, while
// exit_group held the group lock (and pids_lock) and took the sighand lock:
// the whole emulator froze. Children here exit_group from a thread while the
// parent keeps stopping and continuing them.
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void sleep_us(long us) {
    struct timespec ts = {us / 1000000, (us % 1000000) * 1000};
    nanosleep(&ts, NULL);
}

static void *napper(void *arg) {
    (void) arg;
    for (;;)
        sleep_us(500);
    return NULL;
}

static void *exiter(void *arg) {
    sleep_us((long) arg);
    syscall(SYS_exit_group, 0);
    return NULL;
}

int main(void) {
    int done = 0, hung = 0;
    for (int round = 0; round < 40; round++) {
        fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) {
            pthread_t t;
            for (int i = 0; i < 3; i++)
                pthread_create(&t, NULL, napper, NULL);
            pthread_create(&t, NULL, exiter, (void *) (long) (2000 + round * 250));
            for (;;)
                sleep_us(500);
        }
        struct timespec start, now;
        clock_gettime(CLOCK_MONOTONIC, &start);
        int status;
        for (;;) {
            kill(pid, SIGTSTP);
            kill(pid, SIGCONT);
            pid_t r = waitpid(pid, &status, WNOHANG);
            if (r == pid) {
                done++;
                break;
            }
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (now.tv_sec - start.tv_sec > 10) {
                hung++;
                kill(pid, SIGKILL);
                waitpid(pid, &status, 0);
                break;
            }
            sleep_us(200);
        }
    }
    printf("%d children exited, %d did not within 10 s\n", done, hung);
    printf("stop-exit: %d failure(s)\n", hung);
    return hung ? 1 : 0;
}
