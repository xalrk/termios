// Unit tests for app/SafeFile.c, including a hostile state directory: a FIFO,
// symbolic links, a device link and a 100 MB file must be refused at once.
// tests/background/run.sh builds and runs them.

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "SafeFile.h"

static int failures;

#define CHECK(...) do { \
    if (!(__VA_ARGS__)) { \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #__VA_ARGS__); \
        failures++; \
    } \
} while (0)

static char dir[64];

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double) ts.tv_sec + (double) ts.tv_nsec / 1e9;
}

// Rotates between buffers, so two results can be used in one call.
static const char *at(const char *name) {
    static char paths[4][256];
    static int next;
    char *path = paths[next++ % 4];
    snprintf(path, 256, "%s/%s", dir, name);
    return path;
}

static void write_file(const char *name, const char *text) {
    FILE *f = fopen(at(name), "w");
    fputs(text, f);
    fclose(f);
}

static void test_regular(void) {
    write_file("a.json", "{\"x\":1}");
    char *data = NULL;
    size_t length = 0;
    CHECK(safe_read(at("a.json"), 100, &data, &length) == 0);
    CHECK(length == 7 && strcmp(data, "{\"x\":1}") == 0);
    free(data);
    CHECK(safe_read(at("a.json"), 3, &data, &length) == -EFBIG);
    CHECK(safe_read(at("missing"), 100, &data, &length) == -ENOENT);

    CHECK(safe_write_atomic(dir, "b.json", "hello", 5) == 0);
    CHECK(safe_read(at("b.json"), 100, &data, &length) == 0 && strcmp(data, "hello") == 0);
    free(data);
    CHECK(safe_write_atomic(dir, "../escape", "x", 1) == -EINVAL);
    CHECK(safe_write_atomic(dir, ".hidden", "x", 1) == -EINVAL);

    CHECK(safe_append(at("log"), "one\n", 4, 1 << 20) == 0);
    CHECK(safe_append(at("log"), "two\n", 4, 1 << 20) == 0);
    CHECK(safe_read(at("log"), 100, &data, &length) == 0 && strcmp(data, "one\ntwo\n") == 0);
    free(data);
    CHECK(safe_append(at("log"), "three\n", 6, 4) == 0); // rotates first
    CHECK(access(at("log.1"), F_OK) == 0);
    CHECK(safe_read(at("log"), 100, &data, &length) == 0 && strcmp(data, "three\n") == 0);
    free(data);

    write_file("tail", "first line\nsecond\nthird\n");
    CHECK(safe_read_tail(at("tail"), 13, &data, &length) == 0);
    CHECK(strcmp(data, "third\n") == 0);
    free(data);
    CHECK(safe_read_tail(at("tail"), 1000, &data, &length) == 0);
    CHECK(strcmp(data, "first line\nsecond\nthird\n") == 0);
    free(data);
}

static void test_hostile(void) {
    char *data = NULL;
    size_t length = 0;
    double start = now();

    // A FIFO: reading would wait for a writer, writing for a reader.
    CHECK(mkfifo(at("fifo"), 0644) == 0);
    CHECK(safe_read(at("fifo"), 100, &data, &length) == -EINVAL);
    CHECK(safe_read_tail(at("fifo"), 100, &data, &length) == -EINVAL);
    CHECK(safe_append(at("fifo"), "x", 1, 100) == -EINVAL);
    // Replacing it renames over the FIFO without opening it.
    CHECK(safe_write_atomic(dir, "fifo", "ok", 2) == 0);
    CHECK(safe_read(at("fifo"), 100, &data, &length) == 0 && strcmp(data, "ok") == 0);
    free(data);

    // A link to a file outside: never followed for reading or appending.
    write_file("target", "secret");
    CHECK(symlink(at("target"), at("link")) == 0);
    CHECK(safe_read(at("link"), 100, &data, &length) == -ELOOP);
    CHECK(safe_append(at("link"), "x", 1, 100) == -ELOOP);
    CHECK(safe_read(at("target"), 100, &data, &length) == 0 && strcmp(data, "secret") == 0);
    free(data);
    // A dangling link is not created through either.
    CHECK(symlink(at("nowhere"), at("dangling")) == 0);
    CHECK(safe_append(at("dangling"), "x", 1, 100) == -ELOOP);
    CHECK(access(at("nowhere"), F_OK) != 0);
    // An atomic write replaces the link itself, leaving the target alone.
    CHECK(safe_write_atomic(dir, "link", "new", 3) == 0);
    CHECK(safe_read(at("target"), 100, &data, &length) == 0 && strcmp(data, "secret") == 0);
    free(data);

    // A link to a terminal device.
    CHECK(symlink("/dev/tty", at("tty")) == 0);
    CHECK(safe_read(at("tty"), 100, &data, &length) == -ELOOP);
    CHECK(safe_clear_special(at("tty")) == 1);
    CHECK(access(at("tty"), F_OK) != 0);
    CHECK(safe_clear_special(at("target")) == 0);
    CHECK(safe_clear_special(at("missing")) == 0);

    // A directory that is a link: refused for atomic writes.
    char linked_dir[256];
    snprintf(linked_dir, sizeof(linked_dir), "%s/dirlink", dir);
    CHECK(symlink("/tmp", linked_dir) == 0);
    CHECK(safe_write_atomic(linked_dir, "x", "x", 1) == -ENOTDIR);

    // A 100 MB file: refused by size without reading it.
    int fd = open(at("huge"), O_WRONLY | O_CREAT, 0644);
    CHECK(fd >= 0 && ftruncate(fd, 100L * 1024 * 1024) == 0);
    close(fd);
    CHECK(safe_read(at("huge"), 256 * 1024, &data, &length) == -EFBIG);
    CHECK(safe_read_tail(at("huge"), 4096, &data, &length) == 0 && length <= 4096);
    free(data);

    // All of it returns at once.
    CHECK(now() - start < 2.0);
}

static void test_json_depth(void) {
    CHECK(safe_json_depth_ok("{\"a\":[1,{\"b\":2}]}", 17, 3));
    CHECK(!safe_json_depth_ok("{\"a\":[1,{\"b\":2}]}", 17, 2));
    CHECK(safe_json_depth_ok("{\"a\":\"[[[[[[\"}", 14, 1));
    CHECK(safe_json_depth_ok("{\"a\":\"\\\"[[[[\"}", 15, 1));
    CHECK(!safe_json_depth_ok("]", 1, 5));
    size_t n = 100000;
    char *deep = malloc(n);
    memset(deep, '[', n);
    CHECK(!safe_json_depth_ok(deep, n, 64));
    free(deep);
}

static void test_launch_count(void) {
    CHECK(launch_count_increment(dir, "launches") == 1);
    CHECK(launch_count_increment(dir, "launches") == 2);
    CHECK(launch_count_reset(dir, "launches") == 0);
    CHECK(launch_count_increment(dir, "launches") == 1);
    // A planted FIFO or garbage does not stop counting.
    unlink(at("launches"));
    CHECK(mkfifo(at("launches"), 0644) == 0);
    CHECK(launch_count_increment(dir, "launches") == 1);
    write_file("launches", "not a number");
    CHECK(launch_count_increment(dir, "launches") == 1);
}

int main(void) {
    snprintf(dir, sizeof(dir), "/tmp/safe-file-XXXXXX");
    if (mkdtemp(dir) == NULL)
        return 2;
    test_regular();
    test_hostile();
    test_json_depth();
    test_launch_count();
    char command[128];
    snprintf(command, sizeof(command), "rm -rf %s", dir);
    if (system(command) != 0)
        fprintf(stderr, "cleanup failed\n");
    if (failures != 0) {
        fprintf(stderr, "safe file: %d failures\n", failures);
        return 1;
    }
    printf("safe file: all tests passed\n");
    return 0;
}
