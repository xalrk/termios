// System-call probes for bind-mounted directories, run inside the guest by
// guest.sh. Each prints one line and exits 0 when the call succeeded.
//
//   mounts-probe rename SRC DST          rename(2), without the copy fallback of mv
//   mounts-probe utimens FILE SEC NSEC   set atime and mtime with nanoseconds
//   mounts-probe mtime FILE              print the mtime as SEC.NSEC
//   mounts-probe fcntl-hold FILE SECONDS hold a POSIX write lock for a while
//   mounts-probe fcntl-try FILE          print "locked" or "free"
//   mounts-probe mmap-write FILE         write "mmap" at offset 0 through MAP_SHARED
//   mounts-probe fchmod FILE MODE        fchmod(2) through a read-only descriptor
//   mounts-probe link SRC DST            link(2), with no lookup of SRC before it
//   mounts-probe access FILE             access(X_OK) and faccessat(X_OK, AT_EACCESS)
//   mounts-probe stat-loop DIR PASSES    lstat every entry of DIR PASSES times, print the time
//   mounts-probe swap-race DIR SECONDS   use names in DIR while another process swaps them

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fail(const char *what) {
    printf("%s: %s (errno %d)\n", what, strerror(errno), errno);
    return 1;
}

static struct flock write_lock(short type) {
    struct flock lock;
    memset(&lock, 0, sizeof(lock));
    lock.l_type = type;
    lock.l_whence = SEEK_SET;
    return lock;
}

// Swaps DIR/mine with DIR/secret and DIR/dir with DIR/theirs in one process
// while others open, stat, and create through the first name of each pair.
// Fails when a read shows the content of the secret file.
static int swap_race(const char *dir, int seconds) {
    if (chdir(dir) < 0)
        return perror("chdir"), 1;
    time_t end = time(NULL) + seconds;
    pid_t swapper = fork();
    if (swapper < 0)
        return perror("fork"), 1;
    if (swapper == 0) {
        alarm((unsigned) seconds + 5);
        while (time(NULL) < end) {
            if (syscall(SYS_renameat2, AT_FDCWD, "mine", AT_FDCWD, "secret", 2 /* RENAME_EXCHANGE */) < 0 ||
                    syscall(SYS_renameat2, AT_FDCWD, "dir", AT_FDCWD, "theirs", 2) < 0)
                _exit(1);
        }
        _exit(0);
    }
    int leaked = 0;
    long rounds = 0;
    while (time(NULL) < end && !leaked) {
        struct stat st;
        char text[16] = "", name[64];
        lstat("mine", &st);
        lstat("secret", &st);
        int fd = open("mine", O_RDONLY);
        if (fd >= 0) {
            if (read(fd, text, sizeof(text) - 1) > 0 && strncmp(text, "secret", 6) == 0)
                leaked = 1;
            close(fd);
        }
        snprintf(name, sizeof(name), "dir/file%ld", rounds++ % 8);
        fd = open(name, O_WRONLY | O_CREAT, 0644);
        if (fd >= 0)
            close(fd);
        unlink(name);
    }
    int status;
    waitpid(swapper, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return printf("the swapping stopped\n"), 1;
    printf("%ld rounds%s\n", rounds, leaked ? ", read the secret" : "");
    return leaked;
}

int main(int argc, char **argv) {
    if (argc == 4 && strcmp(argv[1], "rename") == 0) {
        if (rename(argv[2], argv[3]) < 0)
            return fail("rename");
        printf("rename ok\n");
        return 0;
    }
    if (argc == 5 && strcmp(argv[1], "utimens") == 0) {
        struct timespec times[2];
        times[0].tv_sec = times[1].tv_sec = atol(argv[3]);
        times[0].tv_nsec = times[1].tv_nsec = atol(argv[4]);
        if (utimensat(AT_FDCWD, argv[2], times, 0) < 0)
            return fail("utimensat");
        printf("utimensat ok\n");
        return 0;
    }
    if (argc == 3 && strcmp(argv[1], "mtime") == 0) {
        struct stat st;
        if (stat(argv[2], &st) < 0)
            return fail("stat");
        printf("%lld.%09ld\n", (long long) st.st_mtim.tv_sec, (long) st.st_mtim.tv_nsec);
        return 0;
    }
    if (argc == 4 && strcmp(argv[1], "fcntl-hold") == 0) {
        int fd = open(argv[2], O_RDWR);
        struct flock lock = write_lock(F_WRLCK);
        if (fd < 0)
            return fail("open");
        if (fcntl(fd, F_SETLKW, &lock) < 0)
            return fail("F_SETLKW");
        printf("held\n");
        fflush(stdout);
        sleep((unsigned) atoi(argv[3]));
        return 0;
    }
    if (argc == 3 && strcmp(argv[1], "fcntl-try") == 0) {
        int fd = open(argv[2], O_RDWR);
        struct flock lock = write_lock(F_WRLCK);
        if (fd < 0)
            return fail("open");
        if (fcntl(fd, F_SETLK, &lock) < 0) {
            if (errno == EAGAIN || errno == EACCES) {
                printf("locked\n");
                return 0;
            }
            return fail("F_SETLK");
        }
        printf("free\n");
        return 0;
    }
    if (argc == 3 && strcmp(argv[1], "mmap-write") == 0) {
        int fd = open(argv[2], O_RDWR);
        if (fd < 0)
            return fail("open");
        char *map = mmap(NULL, 4, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED)
            return fail("mmap");
        memcpy(map, "mmap", 4);
        if (msync(map, 4, MS_SYNC) < 0)
            return fail("msync");
        munmap(map, 4);
        close(fd);
        printf("mmap-write ok\n");
        return 0;
    }
    if (argc == 4 && strcmp(argv[1], "fchmod") == 0) {
        int fd = open(argv[2], O_RDONLY);
        if (fd < 0)
            return fail("open");
        if (fchmod(fd, (mode_t) strtol(argv[3], NULL, 8)) < 0)
            return fail("fchmod");
        printf("fchmod ok\n");
        return 0;
    }
    if (argc == 4 && strcmp(argv[1], "link") == 0) {
        if (link(argv[2], argv[3]) < 0)
            return fail("link");
        printf("link ok\n");
        return 0;
    }
    if (argc == 4 && strcmp(argv[1], "swap-race") == 0)
        return swap_race(argv[2], atoi(argv[3]));
    if (argc == 3 && strcmp(argv[1], "access") == 0) {
        int plain = access(argv[2], X_OK) == 0 ? 0 : errno;
        int effective = faccessat(AT_FDCWD, argv[2], X_OK, AT_EACCESS) == 0 ? 0 : errno;
        printf("access %s, faccessat %s\n", plain ? strerror(plain) : "ok", effective ? strerror(effective) : "ok");
        return plain != 0 || effective != 0;
    }
    if (argc == 4 && strcmp(argv[1], "stat-loop") == 0) {
        int passes = atoi(argv[3]);
        long count = 0;
        struct timespec start, end;
        clock_gettime(CLOCK_MONOTONIC, &start);
        for (int pass = 0; pass < passes; pass++) {
            DIR *dir = opendir(argv[2]);
            if (dir == NULL)
                return fail("opendir");
            struct dirent *entry;
            while ((entry = readdir(dir)) != NULL) {
                char path[4096];
                struct stat st;
                snprintf(path, sizeof(path), "%s/%s", argv[2], entry->d_name);
                if (lstat(path, &st) == 0)
                    count++;
            }
            closedir(dir);
        }
        clock_gettime(CLOCK_MONOTONIC, &end);
        long ms = (end.tv_sec - start.tv_sec) * 1000 + (end.tv_nsec - start.tv_nsec) / 1000000;
        printf("%ld stats in %ld ms\n", count, ms);
        return 0;
    }
    fprintf(stderr, "usage: %s rename|utimens|mtime|fcntl-hold|fcntl-try|mmap-write|fchmod|link|access|stat-loop ...\n", argv[0]);
    return 2;
}
