// A file that a running program was started from cannot be opened for
// writing or truncated by name (ETXTBSY), as on Linux; reading, unlinking
// and renaming over it work. The refusal lasts while any process runs the
// file (a forked child too) and ends when the last one exits or execs
// something else.
//
//   etxtbsy DIR
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %d: %s (errno %s)\n", __LINE__, #cond, strerror(errno)); failures++; } } while (0)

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
    close(out);
    return n < 0 ? -1 : 0;
}

// Whether opening path for writing (with these flags) is refused as busy.
static bool busy(const char *path, int flags) {
    int fd = open(path, flags);
    if (fd >= 0) {
        close(fd);
        return false;
    }
    return errno == ETXTBSY;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && strcmp(argv[1], "victim") == 0) {
        // Report "ready", then optionally fork a child that outlives us; wait
        // for a byte on stdin (each process).
        bool fork_child = argc > 2 && strcmp(argv[2], "fork") == 0;
        if (fork_child) {
            pid_t pid = fork();
            if (pid == 0) {
                char c;
                if (write(1, "c", 1) != 1) _exit(2);
                if (read(0, &c, 1) != 1) _exit(3);
                _exit(0);
            }
        }
        if (write(1, "r", 1) != 1) return 2;
        if (!fork_child) {
            char c;
            if (read(0, &c, 1) != 1) return 3;
        }
        return 0;
    }
    if (argc != 2) {
        fprintf(stderr, "usage: etxtbsy DIR\n");
        return 2;
    }
    char victim[512], other[512];
    snprintf(victim, sizeof(victim), "%s/etxtbsy-victim", argv[1]);
    snprintf(other, sizeof(other), "%s/etxtbsy-other", argv[1]);
    if (copy("/proc/self/exe", victim) < 0 || copy("/proc/self/exe", other) < 0) {
        perror("copy");
        return 1;
    }
    struct stat before;
    CHECK(stat(victim, &before) == 0);

    for (int round = 0; round < 2; round++) {
        bool forking = round == 1;
        int in[2], out[2];
        CHECK(pipe(in) == 0 && pipe(out) == 0);
        pid_t pid = fork();
        if (pid == 0) {
            dup2(in[0], 0);
            dup2(out[1], 1);
            close(in[1]);
            close(out[0]);
            execl(victim, victim, "victim", forking ? "fork" : "", (char *) NULL);
            _exit(127);
        }
        close(in[0]);
        close(out[1]);
        // Running once "ready" arrives (and the child's "c" when forking).
        char c;
        CHECK(read(out[0], &c, 1) == 1);
        if (forking)
            CHECK(read(out[0], &c, 1) == 1);
        if (forking) {
            // The program exits; its child still runs the file.
            int status;
            CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        }
        CHECK(busy(victim, O_WRONLY));
        CHECK(busy(victim, O_RDWR));
        CHECK(busy(victim, O_WRONLY | O_TRUNC));
        errno = 0;
        CHECK(truncate(victim, 0) == -1 && errno == ETXTBSY);
        struct stat now;
        CHECK(stat(victim, &now) == 0 && now.st_size == before.st_size);
        int r = open(victim, O_RDONLY);
        CHECK(r >= 0);
        close(r);
        // Another copy of the same program is not busy.
        CHECK(!busy(other, O_WRONLY));
        // Let it (or its child) finish.
        CHECK(write(in[1], "x", 1) == 1);
        close(in[1]);
        if (forking) {
            // The child is not ours: wait until it closed the pipe.
            CHECK(read(out[0], &c, 1) == 0);
        } else {
            int status;
            CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
        }
        close(out[0]);
        // The child may still be exiting after closing its descriptors.
        for (int tries = 0; tries < 1000 && busy(victim, O_WRONLY); tries++)
            usleep(10000);
        CHECK(!busy(victim, O_WRONLY));
        printf("round %d (%s) done\n", round, forking ? "a forked child outlives the program" : "one process");
    }
    // A running program's file may still be unlinked or replaced by rename.
    int in[2], out[2];
    CHECK(pipe(in) == 0 && pipe(out) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        execl(victim, victim, "victim", "", (char *) NULL);
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    char c;
    CHECK(read(out[0], &c, 1) == 1);
    CHECK(rename(other, victim) == 0);
    CHECK(!busy(victim, O_WRONLY)); // the new file under the name
    CHECK(write(in[1], "x", 1) == 1);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    unlink(victim);
    if (failures) {
        printf("etxtbsy-failed\n");
        return 1;
    }
    printf("etxtbsy-ok\n");
    return 0;
}
