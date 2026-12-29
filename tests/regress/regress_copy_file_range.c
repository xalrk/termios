// copy_file_range as on Linux: regular files only (a pipe or socket is
// EINVAL, a directory EISDIR), an input open for reading and an output open
// for writing and not appending (else EBADF), no negative offset (EOVERFLOW);
// the offsets given, or else the files' own positions, move by what was
// copied. A write that ends short (here: a tmpfs that is full) leaves the
// input's position just past what was written. iSH copied from a pipe, and
// a write that failed or ended short lost the rest of what it had read
// (the input had moved past it); the tmpfs case needs the guest's root (or
// root) to mount one, and is skipped where mount is refused.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
static void check(int ok, const char *what) {
    printf("  %s  %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok)
        failures++;
}

static void expect_err(ssize_t r, int err, const char *what) {
    char line[160];
    snprintf(line, sizeof(line), "%s: %s (got %zd, %s)", what, strerror(err), r,
            r < 0 ? strerror(errno) : "-");
    check(r == -1 && errno == err, line);
}

#define SIZE 65536
static char data[SIZE];

static int same_as_data(const char *path, off_t from, size_t count) {
    char *buf = malloc(count ? count : 1);
    int fd = open(path, O_RDONLY);
    ssize_t r = fd >= 0 ? pread(fd, buf, count, 0) : -1;
    if (fd >= 0)
        close(fd);
    int same = r == (ssize_t) count && memcmp(buf, data + from, count) == 0;
    free(buf);
    return same;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    char dir[64], src_path[96], dst_path[96], mnt[96], full_path[128];
    snprintf(dir, sizeof(dir), "/tmp/regress-cfr-%d", (int) getpid());
    snprintf(src_path, sizeof(src_path), "%s/src", dir);
    snprintf(dst_path, sizeof(dst_path), "%s/dst", dir);
    snprintf(mnt, sizeof(mnt), "%s/mnt", dir);
    snprintf(full_path, sizeof(full_path), "%s/full", mnt);
    mkdir("/tmp", 0777);
    if (mkdir(dir, 0700) != 0) {
        printf("mkdir %s: %s\n", dir, strerror(errno));
        return 2;
    }
    for (int i = 0; i < SIZE; i++)
        data[i] = (char) (i * 7 + i / 251);
    int src = open(src_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (src < 0 || write(src, data, SIZE) != SIZE) {
        printf("write %s: %s\n", src_path, strerror(errno));
        return 2;
    }
    lseek(src, 0, SEEK_SET);
    int dst = open(dst_path, O_RDWR | O_CREAT | O_TRUNC, 0600);

    // What is refused.
    int p[2], s[2];
    if (pipe(p) == 0) {
        if (write(p[1], "x", 1) != 1) {}
        expect_err(copy_file_range(p[0], NULL, dst, NULL, 1, 0), EINVAL, "from a pipe");
        expect_err(copy_file_range(src, NULL, p[1], NULL, 1, 0), EINVAL, "to a pipe");
        close(p[0]);
        close(p[1]);
    }
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0) {
        if (write(s[1], "x", 1) != 1) {}
        expect_err(copy_file_range(s[0], NULL, dst, NULL, 1, 0), EINVAL, "from a socket");
        close(s[0]);
        close(s[1]);
    }
    int d = open(dir, O_RDONLY | O_DIRECTORY);
    expect_err(copy_file_range(d, NULL, dst, NULL, 1, 0), EISDIR, "from a directory");
    close(d);
    int wronly = open(src_path, O_WRONLY);
    expect_err(copy_file_range(wronly, NULL, dst, NULL, 1, 0), EBADF, "from a file open for writing only");
    close(wronly);
    int rdonly = open(dst_path, O_RDONLY);
    expect_err(copy_file_range(src, NULL, rdonly, NULL, 1, 0), EBADF, "to a file open for reading only");
    close(rdonly);
    int append = open(dst_path, O_WRONLY | O_APPEND);
    expect_err(copy_file_range(src, NULL, append, NULL, 1, 0), EBADF, "to a file open for appending");
    close(append);
    loff_t negative = -1;
    expect_err(copy_file_range(src, &negative, dst, NULL, 1, 0), EOVERFLOW, "with a negative offset");
    check(lseek(src, 0, SEEK_CUR) == 0 && lseek(dst, 0, SEEK_CUR) == 0,
            "nothing refused moved a position");

    // With the files' positions.
    ssize_t r = copy_file_range(src, NULL, dst, NULL, 10000, 0);
    check(r == 10000, "copy of 10000 bytes from the positions");
    check(lseek(src, 0, SEEK_CUR) == 10000 && lseek(dst, 0, SEEK_CUR) == 10000,
            "both positions moved by 10000");
    check(same_as_data(dst_path, 0, 10000), "the bytes copied are the input's");

    // With offsets: the positions stay.
    loff_t off_in = 100, off_out = 0;
    r = copy_file_range(src, &off_in, dst, &off_out, 5000, 0);
    check(r == 5000 && off_in == 5100 && off_out == 5000, "copy with offsets moves the offsets");
    check(lseek(src, 0, SEEK_CUR) == 10000 && lseek(dst, 0, SEEK_CUR) == 10000,
            "and not the positions");
    check(same_as_data(dst_path, 100, 5000), "the bytes copied with offsets are the input's");

    // A write that ends short: the input moves past what was written only.
    mkdir(mnt, 0700);
    if (mount("none", mnt, "tmpfs", 0, "size=16k") != 0) {
        printf("  skip  short write: mount tmpfs: %s\n", strerror(errno));
    } else {
        int full = open(full_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        lseek(src, 0, SEEK_SET);
        r = copy_file_range(src, NULL, full, NULL, 32768, 0);
        off_t in_pos = lseek(src, 0, SEEK_CUR);
        off_t out_pos = lseek(full, 0, SEEK_CUR);
        char line[160];
        snprintf(line, sizeof(line), "a copy into a full tmpfs ends short (%zd of 32768)", r);
        check(r > 0 && r < 32768, line);
        snprintf(line, sizeof(line), "the input's position is just past what was written (%lld)",
                (long long) in_pos);
        check(r > 0 && in_pos == r && out_pos == r, line);
        close(full);
        check(r > 0 && same_as_data(full_path, 0, (size_t) r), "what was written is the input's");
        unlink(full_path);
        umount(mnt);
    }
    rmdir(mnt);

    close(src);
    close(dst);
    unlink(src_path);
    unlink(dst_path);
    rmdir(dir);
    printf("copy-file-range: %d failure(s)\n", failures);
    return failures != 0;
}
