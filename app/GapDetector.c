// Suspension gap detector (see GapDetector.h).

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "GapDetector.h"

void gap_detector_init(struct gap_detector *detector, double interval, double threshold) {
    memset(detector, 0, sizeof(*detector));
    detector->interval = interval;
    detector->threshold = threshold;
}

bool gap_detector_tick(struct gap_detector *detector, struct gap_sample now, struct gap_record *gap) {
    detector->ticks++;
    if (!detector->started) {
        detector->started = true;
        detector->last = now;
        return false;
    }
    struct gap_sample last = detector->last;
    detector->last = now;
    double elapsed = now.elapsed - last.elapsed;
    double awake = now.awake - last.awake;
    if (!(elapsed >= 0) || !(awake >= 0))
        return false; // a clock went backwards; start again from this tick
    if (elapsed < detector->interval + detector->threshold)
        return false;
    struct gap_record record = {
        .wall_start = last.wall,
        .wall_end = now.wall,
        .duration = elapsed,
        .asleep = elapsed > awake ? elapsed - awake : 0,
        .wall_skew = (now.wall - last.wall) - elapsed,
    };
    detector->gaps++;
    detector->total += elapsed;
    if (elapsed > detector->longest.duration)
        detector->longest = record;
    detector->recent[detector->recent_next] = record;
    detector->recent_next = (detector->recent_next + 1) % GAP_HISTORY;
    if (detector->recent_count < GAP_HISTORY)
        detector->recent_count++;
    if (gap != NULL)
        *gap = record;
    return true;
}

size_t gap_detector_recent(const struct gap_detector *detector, struct gap_record *out, size_t max) {
    size_t count = detector->recent_count < max ? detector->recent_count : max;
    // The oldest of the last `count` entries.
    size_t start = (detector->recent_next + GAP_HISTORY - count) % GAP_HISTORY;
    for (size_t i = 0; i < count; i++)
        out[i] = detector->recent[(start + i) % GAP_HISTORY];
    return count;
}

static double clock_seconds(clockid_t clock) {
    struct timespec ts;
    if (clock_gettime(clock, &ts) != 0)
        return 0;
    return (double) ts.tv_sec + (double) ts.tv_nsec / 1e9;
}

struct gap_sample gap_sample_now(void) {
#if defined(__APPLE__)
    // Darwin: CLOCK_MONOTONIC continues while the system sleeps,
    // CLOCK_UPTIME_RAW does not.
    return (struct gap_sample) {
        .awake = clock_seconds(CLOCK_UPTIME_RAW),
        .elapsed = clock_seconds(CLOCK_MONOTONIC),
        .wall = clock_seconds(CLOCK_REALTIME),
    };
#else
    return (struct gap_sample) {
        .awake = clock_seconds(CLOCK_MONOTONIC),
        .elapsed = clock_seconds(CLOCK_BOOTTIME),
        .wall = clock_seconds(CLOCK_REALTIME),
    };
#endif
}

int gap_format_time(double wall, char *buffer, size_t size) {
    time_t seconds = (time_t) floor(wall);
    struct tm tm;
    if (gmtime_r(&seconds, &tm) == NULL)
        return snprintf(buffer, size, "?");
    return snprintf(buffer, size, "%04d-%02d-%02dT%02d:%02d:%02dZ", tm.tm_year + 1900, tm.tm_mon + 1,
            tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
}

int gap_format_record(const struct gap_record *gap, char *buffer, size_t size) {
    char start[32];
    gap_format_time(gap->wall_start, start, sizeof(start));
    return snprintf(buffer, size, "%s %.1f s (asleep %.1f s)", start, gap->duration, gap->asleep);
}

int gap_log_append(const char *path, const struct gap_record *gap, const char *context, size_t max_bytes) {
    struct stat st;
    if (stat(path, &st) == 0 && (size_t) st.st_size > max_bytes) {
        char rotated[1024];
        if (snprintf(rotated, sizeof(rotated), "%s.1", path) < (int) sizeof(rotated))
            rename(path, rotated);
    }
    char line[512];
    int length = gap_format_record(gap, line, sizeof(line));
    if (length < 0 || (size_t) length >= sizeof(line))
        return -EINVAL;
    int more = snprintf(line + length, sizeof(line) - (size_t) length, "%s%s\n",
            context != NULL && context[0] != '\0' ? " " : "", context != NULL ? context : "");
    if (more < 0 || (size_t) (length + more) >= sizeof(line)) {
        line[sizeof(line) - 2] = '\n';
        line[sizeof(line) - 1] = '\0';
        more = (int) (sizeof(line) - 1) - length;
    }
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0)
        return -errno;
    // One write, so concurrent appends do not interleave within a line.
    ssize_t written = write(fd, line, (size_t) (length + more));
    int err = written < 0 ? -errno : 0;
    close(fd);
    return err;
}

// --- Heartbeat thread ---

static pthread_mutex_t monitor_lock = PTHREAD_MUTEX_INITIALIZER;
static bool monitor_started;
static struct gap_detector monitor;
static gap_callback monitor_callback;
static void *monitor_context;

static void monitor_tick(void) {
    struct gap_record gap;
    pthread_mutex_lock(&monitor_lock);
    bool found = monitor_started && gap_detector_tick(&monitor, gap_sample_now(), &gap);
    gap_callback callback = monitor_callback;
    void *context = monitor_context;
    pthread_mutex_unlock(&monitor_lock);
    if (found && callback != NULL)
        callback(&gap, context);
}

static void *monitor_main(void *argument) {
    (void) argument;
    double interval = monitor.interval;
    struct timespec pause = {
        .tv_sec = (time_t) interval,
        .tv_nsec = (long) ((interval - floor(interval)) * 1e9),
    };
    for (;;) {
        // A suspended process wakes here late; the next tick finds the gap.
        nanosleep(&pause, NULL);
        monitor_tick();
    }
    return NULL;
}

int gap_monitor_start(double interval, double threshold, gap_callback callback, void *context) {
    if (!(interval > 0) || !(threshold >= 0))
        return -1;
    pthread_mutex_lock(&monitor_lock);
    if (monitor_started) {
        pthread_mutex_unlock(&monitor_lock);
        return -1;
    }
    gap_detector_init(&monitor, interval, threshold);
    gap_detector_tick(&monitor, gap_sample_now(), NULL);
    monitor_callback = callback;
    monitor_context = context;
    monitor_started = true;
    pthread_mutex_unlock(&monitor_lock);
    pthread_t thread;
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
    int err = pthread_create(&thread, &attributes, monitor_main, NULL);
    pthread_attr_destroy(&attributes);
    if (err != 0) {
        pthread_mutex_lock(&monitor_lock);
        monitor_started = false;
        pthread_mutex_unlock(&monitor_lock);
        return -1;
    }
    return 0;
}

void gap_monitor_poke(void) {
    monitor_tick();
}

bool gap_monitor_snapshot(struct gap_detector *out) {
    pthread_mutex_lock(&monitor_lock);
    bool started = monitor_started;
    if (started)
        *out = monitor;
    pthread_mutex_unlock(&monitor_lock);
    return started;
}

void gap_monitor_clear(void) {
    pthread_mutex_lock(&monitor_lock);
    if (monitor_started) {
        struct gap_sample last = monitor.last;
        uint64_t ticks = monitor.ticks;
        gap_detector_init(&monitor, monitor.interval, monitor.threshold);
        monitor.started = true;
        monitor.last = last;
        monitor.ticks = ticks;
    }
    pthread_mutex_unlock(&monitor_lock);
}
