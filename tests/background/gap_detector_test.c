// Unit tests for app/GapDetector.c; tests/background/run.sh builds and runs them.

#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "GapDetector.h"

static int failures;

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition); \
        failures++; \
    } \
} while (0)

static bool near(double a, double b) {
    return fabs(a - b) < 1e-6;
}

static struct gap_sample sample(double awake, double elapsed, double wall) {
    return (struct gap_sample) {.awake = awake, .elapsed = elapsed, .wall = wall};
}

static void test_regular_ticks(void) {
    struct gap_detector d;
    gap_detector_init(&d, 2, 3);
    struct gap_record gap;
    CHECK(!gap_detector_tick(&d, sample(0, 0, 1000), &gap));
    for (int i = 1; i <= 10; i++)
        CHECK(!gap_detector_tick(&d, sample(2.0 * i, 2.0 * i, 1000 + 2.0 * i), &gap));
    // Late but under interval + threshold.
    CHECK(!gap_detector_tick(&d, sample(24.9, 24.9, 1024.9), &gap));
    CHECK(d.gaps == 0);
    CHECK(d.ticks == 12);
}

static void test_suspension(void) {
    struct gap_detector d;
    gap_detector_init(&d, 2, 3);
    struct gap_record gap;
    gap_detector_tick(&d, sample(100, 100, 5000), NULL);
    // Frozen for 600 s, of which the device slept 450 s.
    CHECK(gap_detector_tick(&d, sample(250, 700, 5600), &gap));
    CHECK(!gap.device_asleep);
    CHECK(near(gap.duration, 600));
    CHECK(near(gap.asleep, 450));
    CHECK(near(gap.wall_start, 5000));
    CHECK(near(gap.wall_end, 5600));
    CHECK(near(gap.wall_skew, 0));
    CHECK(d.gaps == 1);
    CHECK(near(d.total, 600));
    CHECK(near(d.longest.duration, 600));
    // A second, shorter gap keeps the longest.
    CHECK(gap_detector_tick(&d, sample(260, 710, 5610), &gap));
    CHECK(near(gap.duration, 10));
    CHECK(near(d.longest.duration, 600));
    CHECK(near(d.total, 610));
}

static void test_device_sleep(void) {
    struct gap_detector d;
    gap_detector_init(&d, 2, 3);
    struct gap_record gap;
    gap_detector_tick(&d, sample(100, 100, 5000), NULL);
    // 600 s passed, all but 2 s of it asleep: device sleep, not a suspension.
    CHECK(gap_detector_tick(&d, sample(102, 700, 5600), &gap));
    CHECK(gap.device_asleep);
    CHECK(d.gaps == 0 && d.sleeps == 1);
    CHECK(d.total == 0 && d.longest.duration == 0);
    char line[128];
    gap_format_record(&gap, line, sizeof(line));
    CHECK(strstr(line, "(device asleep)") != NULL);
    // Still in the recent list.
    struct gap_record recent[1];
    CHECK(gap_detector_recent(&d, recent, 1) == 1 && recent[0].device_asleep);
}

static void test_log_refuses_links(void) {
    char dir[] = "/tmp/gap-dir-XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    char log[128], target[128], fifo[128];
    snprintf(log, sizeof(log), "%s/gaps.log", dir);
    snprintf(target, sizeof(target), "%s/target", dir);
    snprintf(fifo, sizeof(fifo), "%s/fifo.log", dir);
    struct gap_record gap = {.wall_start = 1796072645, .duration = 10};
    CHECK(symlink(target, log) == 0);
    CHECK(gap_log_append(log, &gap, "x", 1 << 20) < 0);
    CHECK(access(target, F_OK) != 0);
    CHECK(mkfifo(fifo, 0644) == 0);
    CHECK(gap_log_append(fifo, &gap, "x", 1 << 20) < 0); // returns at once
    unlink(log);
    unlink(fifo);
    rmdir(dir);
}

static void test_wall_clock_change(void) {
    struct gap_detector d;
    gap_detector_init(&d, 2, 3);
    struct gap_record gap;
    gap_detector_tick(&d, sample(0, 0, 1000), NULL);
    // The wall clock jumped an hour while ticks stayed regular: no gap.
    CHECK(!gap_detector_tick(&d, sample(2, 2, 4602), &gap));
    // A gap reports the wall-clock skew.
    CHECK(gap_detector_tick(&d, sample(12, 12, 4622), &gap));
    CHECK(near(gap.wall_skew, 10));
}

static void test_clock_backwards(void) {
    struct gap_detector d;
    gap_detector_init(&d, 2, 3);
    struct gap_record gap;
    gap_detector_tick(&d, sample(50, 50, 1000), NULL);
    CHECK(!gap_detector_tick(&d, sample(10, 10, 1002), &gap));
    CHECK(d.gaps == 0);
    // The baseline restarted at the backwards sample.
    CHECK(gap_detector_tick(&d, sample(30, 30, 1022), &gap));
    CHECK(near(gap.duration, 20));
}

static void test_history(void) {
    struct gap_detector d;
    gap_detector_init(&d, 1, 1);
    double t = 0;
    gap_detector_tick(&d, sample(t, t, t), NULL);
    for (int i = 0; i < GAP_HISTORY + 5; i++) {
        t += 10 + i;
        gap_detector_tick(&d, sample(t, t, t), NULL);
    }
    struct gap_record recent[GAP_HISTORY];
    size_t count = gap_detector_recent(&d, recent, GAP_HISTORY);
    CHECK(count == GAP_HISTORY);
    // Oldest first: the first 5 gaps were overwritten.
    CHECK(near(recent[0].duration, 10 + 5));
    CHECK(near(recent[GAP_HISTORY - 1].duration, 10 + GAP_HISTORY + 4));
    struct gap_record last2[2];
    CHECK(gap_detector_recent(&d, last2, 2) == 2);
    CHECK(near(last2[1].duration, 10 + GAP_HISTORY + 4));
    CHECK(near(last2[0].duration, 10 + GAP_HISTORY + 3));
    CHECK(d.gaps == GAP_HISTORY + 5);
}

static void test_format_and_log(void) {
    char line[128];
    struct gap_record gap = {.wall_start = 1796072645, .duration = 754.25, .asleep = 700};
    gap_format_record(&gap, line, sizeof(line));
    CHECK(strcmp(line, "2026-11-30T21:04:05Z 754.2 s (asleep 700.0 s)") == 0 ||
            strcmp(line, "2026-11-30T21:04:05Z 754.3 s (asleep 700.0 s)") == 0);

    char path[] = "/tmp/gap-log-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    close(fd);
    CHECK(gap_log_append(path, &gap, "background mode=auto", 1 << 20) == 0);
    CHECK(gap_log_append(path, &gap, NULL, 1 << 20) == 0);
    FILE *file = fopen(path, "r");
    char first[256] = "", second[256] = "";
    CHECK(file != NULL && fgets(first, sizeof(first), file) != NULL && fgets(second, sizeof(second), file) != NULL);
    if (file != NULL)
        fclose(file);
    CHECK(strstr(first, " background mode=auto\n") != NULL);
    CHECK(strstr(second, "(asleep 700.0 s)\n") != NULL);

    // Rotation once the file is over the limit.
    CHECK(gap_log_append(path, &gap, "third", 10) == 0);
    char rotated[64];
    snprintf(rotated, sizeof(rotated), "%s.1", path);
    CHECK(access(rotated, F_OK) == 0);
    file = fopen(path, "r");
    char only[256] = "";
    CHECK(file != NULL && fgets(only, sizeof(only), file) != NULL);
    CHECK(file == NULL || fgets(second, sizeof(second), file) == NULL);
    if (file != NULL)
        fclose(file);
    CHECK(strstr(only, " third\n") != NULL);
    unlink(path);
    unlink(rotated);
}

static void test_clocks(void) {
    struct gap_sample a = gap_sample_now();
    struct timespec pause = {0, 20 * 1000 * 1000};
    nanosleep(&pause, NULL);
    struct gap_sample b = gap_sample_now();
    CHECK(b.elapsed > a.elapsed);
    CHECK(b.awake > a.awake);
    CHECK(b.wall > 1.6e9);
}

// Stops a child running the heartbeat with SIGSTOP, the way iOS freezes a
// suspended app, and checks that the child reports the gap after SIGCONT.
static int pipe_fd = -1;

static void child_gap(const struct gap_record *gap, void *context) {
    (void) context;
    char line[128];
    int n = snprintf(line, sizeof(line), "%.3f %.3f\n", gap->duration, gap->asleep);
    if (write(pipe_fd, line, (size_t) n) < 0)
        _exit(3);
}

static void test_monitor_stop_continue(void) {
    int fds[2];
    CHECK(pipe(fds) == 0);
    pid_t child = fork();
    if (child == 0) {
        close(fds[0]);
        pipe_fd = fds[1];
        if (gap_monitor_start(0.1, 0.4, child_gap, NULL) != 0)
            _exit(2);
        if (gap_monitor_start(0.1, 0.4, child_gap, NULL) != -1)
            _exit(4);
        sleep(30);
        _exit(0);
    }
    close(fds[1]);
    struct timespec settle = {0, 400 * 1000 * 1000};
    nanosleep(&settle, NULL);
    kill(child, SIGSTOP);
    sleep(2);
    kill(child, SIGCONT);
    char buffer[128] = "";
    ssize_t n = read(fds[0], buffer, sizeof(buffer) - 1);
    kill(child, SIGKILL);
    int status;
    waitpid(child, &status, 0);
    close(fds[0]);
    CHECK(n > 0);
    double duration = 0, asleep = -1;
    CHECK(sscanf(buffer, "%lf %lf", &duration, &asleep) == 2);
    CHECK(duration >= 1.9 && duration < 10);
    CHECK(asleep >= 0 && asleep < 1);
}

static void test_monitor_in_process(void) {
    // Before the monitor starts, a snapshot reports nothing.
    struct gap_detector snapshot;
    CHECK(!gap_monitor_snapshot(&snapshot));
    gap_monitor_poke();
    CHECK(gap_monitor_start(0, 1, NULL, NULL) == -1);
}

int main(void) {
    test_regular_ticks();
    test_suspension();
    test_wall_clock_change();
    test_device_sleep();
    test_log_refuses_links();
    test_clock_backwards();
    test_history();
    test_format_and_log();
    test_clocks();
    test_monitor_in_process();
    test_monitor_stop_continue();
    if (failures != 0) {
        fprintf(stderr, "gap detector: %d failures\n", failures);
        return 1;
    }
    printf("gap detector: all tests passed\n");
    return 0;
}
