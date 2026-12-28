// Memory, System V IPC and message queues at the edges.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef MADV_WIPEONFORK
#define MADV_WIPEONFORK 18
#endif
#ifndef F_ADD_SEALS
#define F_ADD_SEALS 1033
#endif

static int failures;
#define CHECK(ok, what) do { if (!(ok)) { printf("FAIL %s (errno %d)\n", what, errno); failures++; } } while (0)
#define FAILS(call, code, what) do { errno = 0; long r_ = (long) (call); \
    CHECK(r_ == -1 && errno == (code), what); } while (0)

static void mappings(void) {
    long page = sysconf(_SC_PAGESIZE);
    FAILS(mmap(NULL, 0, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0), EINVAL, "mmap of nothing");
    FAILS(mmap(NULL, page, PROT_READ, MAP_ANONYMOUS, -1, 0), EINVAL, "mmap neither shared nor private");
    FAILS(mmap(NULL, page, PROT_READ, MAP_PRIVATE, -1, 0), EBADF, "mmap of no file");
    char *map = mmap(NULL, 4 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(map, 'x', 4 * page);
    munmap(map + page, page);
    FAILS(madvise(map, 4 * page, MADV_NORMAL), ENOMEM, "advice about a hole");
    FAILS(mlock(map, 4 * page), ENOMEM, "lock with a hole");
    // (A C library may round the address down.)
    FAILS(syscall(SYS_mprotect, map + 1, page, PROT_READ), EINVAL, "mprotect of an address inside a page");
    CHECK(mlock(map, page) == 0, "lock a page");
    FAILS(madvise(map, page, MADV_DONTNEED), EINVAL, "drop a locked page");
    CHECK(munlock(map, page) == 0 && madvise(map, page, MADV_DONTNEED) == 0 && map[0] == 0, "drop it once unlocked");
    map[2 * page] = 'w';
    CHECK(madvise(map + 2 * page, page, MADV_WIPEONFORK) == 0, "wipe on fork");
    pid_t pid = fork();
    if (pid == 0)
        _exit(map[2 * page] != 0 || map[3 * page] != 'x');
    int status;
    waitpid(pid, &status, 0);
    CHECK(status == 0, "the child finds the page wiped, and only that one");
    CHECK(map[2 * page] == 'w', "the parent keeps it");

    // A file position above 4 GiB.
    char name[] = "/tmp/edges-XXXXXX";
    int fd = mkstemp(name);
    unlink(name);
    off_t far = (off_t) 5 << 30;
    CHECK(pwrite(fd, "far", 3, far) == 3, "write far into a file");
    char *at = mmap(NULL, page, PROT_READ, MAP_SHARED, fd, far);
    CHECK(at != MAP_FAILED && memcmp(at, "far", 3) == 0, "map far into a file");
    // The next pages of a file mapping are the file's.
    if (ftruncate(fd, 0) == 0 && ftruncate(fd, 4 * page) == 0 && pwrite(fd, "third", 5, 2 * page) == 5) {
        char *grown = mmap(NULL, page, PROT_READ, MAP_SHARED, fd, 0);
        grown = mremap(grown, page, 4 * page, MREMAP_MAYMOVE);
        CHECK(grown != MAP_FAILED && memcmp(grown + 2 * page, "third", 5) == 0, "a file mapping grows into the file");
    }
    close(fd);

    int zero = open("/dev/zero", O_RDONLY);
    char *shared = mmap(NULL, page, PROT_READ, MAP_SHARED, zero, 0);
    FAILS(mprotect(shared, page, PROT_READ | PROT_WRITE), EACCES, "write access to a map opened read-only");
}

static void seals(void) {
    int fd = syscall(SYS_memfd_create, "sealed", 2u /* MFD_ALLOW_SEALING */);
    if (fd < 0 || ftruncate(fd, 8192) < 0)
        return;
    CHECK(fcntl(fd, F_ADD_SEALS, 2 | 4 | 8 /* shrink, grow, write */) == 0, "seal a memfd");
    FAILS(write(fd, "x", 1), EPERM, "write to it");
    FAILS(ftruncate(fd, 4096), EPERM, "shrink it");
    FAILS(ftruncate(fd, 16384), EPERM, "grow it");
    FAILS(fallocate(fd, 3 /* PUNCH_HOLE | KEEP_SIZE */, 0, 4096), EPERM, "punch a hole into it");
    // Opened again by its descriptor, though it has no name.
    int plain = syscall(SYS_memfd_create, "plain", 0), again;
    char link[40], text[8] = "";
    CHECK(write(plain, "memory", 6) == 6, "write to a memfd");
    snprintf(link, sizeof(link), "/proc/self/fd/%d", plain);
    again = open(link, O_RDONLY);
    CHECK(again >= 0 && read(again, text, 7) == 6 && strcmp(text, "memory") == 0, "open it again from the start");
    close(again);
    again = open(link, O_RDWR | O_TRUNC);
    CHECK(again >= 0 && lseek(plain, 0, SEEK_END) == 0, "and empty it");
    close(again);
    FAILS(open(link, O_RDWR | O_CREAT | O_EXCL, 0600), EEXIST, "the link of a descriptor exists");
    close(plain);
    char name[300];
    memset(name, 'n', sizeof(name) - 1);
    name[sizeof(name) - 1] = 0;
    FAILS(syscall(SYS_memfd_create, name, 0), EINVAL, "a name too long");
}

static void system_v(void) {
    int queue = msgget(IPC_PRIVATE, 0600);
    CHECK(queue >= 0, "a message queue");
    struct { long type; char text[8]; } message = {5, "five"};
    CHECK(msgsnd(queue, &message, 5, 0) == 0, "send");
    message.type = 3;
    memcpy(message.text, "thre", 5);
    CHECK(msgsnd(queue, &message, 5, 0) == 0, "send another");
    CHECK(msgrcv(queue, &message, 8, -4, 0) == 5 && message.type == 3, "receive the lowest type up to 4");
    FAILS(msgrcv(queue, &message, 2, 0, 0), E2BIG, "receive into too little room");
    FAILS(msgrcv(queue, &message, 8, 9, IPC_NOWAIT), ENOMSG, "receive a type that is not there");
    msgctl(queue, IPC_RMID, NULL);
    FAILS(msgsnd(queue, &message, 1, 0), EINVAL, "send to a queue that is gone");

    int set = semget(IPC_PRIVATE, 2, 0600);
    CHECK(set >= 0, "semaphores");
    pid_t pid = fork();
    if (pid == 0) {
        struct sembuf up = {0, 3, SEM_UNDO};
        semop(set, &up, 1);
        _exit(0);
    }
    waitpid(pid, NULL, 0);
    CHECK(semctl(set, 0, GETVAL) == 0, "SEM_UNDO when the process ends");
    struct sembuf down = {1, -1, IPC_NOWAIT};
    FAILS(semop(set, &down, 1), EAGAIN, "take what is not there");
    semctl(set, 0, IPC_RMID);

    int segment = shmget(IPC_PRIVATE, 4096, 0600);
    char *map = shmat(segment, NULL, 0);
    CHECK(map != (void *) -1, "attach");
    char *look = shmat(segment, NULL, SHM_RDONLY);
    CHECK(look != (void *) -1, "attach for reading");
    FAILS(mprotect(look, 4096, PROT_READ | PROT_WRITE), EACCES, "and then ask to write");
    shmdt(look);
    shmctl(segment, IPC_RMID, NULL);
    strcpy(map, "still here");
    struct shmid_ds state;
    CHECK(strcmp(map, "still here") == 0 && shmctl(segment, IPC_STAT, &state) == 0 && state.shm_nattch == 1,
            "a removed segment lives until it is detached");
    CHECK(shmctl(segment, IPC_RMID, NULL) == 0, "and can be removed again");
    shmdt(map);
    FAILS(shmctl(segment, IPC_STAT, &state), EINVAL, "and is gone then");
}

int main(void) {
    mappings();
    seals();
    system_v();
    if (failures == 0)
        printf("edges_memory: ok\n");
    return failures != 0;
}
