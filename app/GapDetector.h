#ifndef GAP_DETECTOR_H
#define GAP_DETECTOR_H

// Detects stretches of time during which this process did not run, such as
// an iOS suspension. A heartbeat ticks at a fixed interval; when the time
// between two ticks exceeds the interval by more than a threshold, the process
// was frozen (or starved) for that long. Plain C with no platform dependencies
// beyond POSIX, so it is unit-tested on Linux and macOS.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// One reading of three clocks, in seconds.
struct gap_sample {
    // Stops while the device sleeps: CLOCK_UPTIME_RAW on Darwin,
    // CLOCK_MONOTONIC on Linux.
    double awake;
    // Keeps counting through sleep: CLOCK_MONOTONIC on Darwin, CLOCK_BOOTTIME
    // on Linux.
    double elapsed;
    // Wall-clock time since the epoch (CLOCK_REALTIME).
    double wall;
};

struct gap_record {
    double wall_start; // wall-clock time of the last tick before the gap
    double wall_end;   // wall-clock time of the tick that found it
    double duration;   // seconds between the two ticks (elapsed clock)
    double asleep;     // part of duration during which the device slept
    double wall_skew;  // wall-clock change minus elapsed change: clock adjustments
    // The whole stretch, but for less than the threshold, was device sleep:
    // the app was not held back while the phone was awake.
    bool device_asleep;
};

#define GAP_HISTORY 32

struct gap_detector {
    double interval;  // expected seconds between ticks
    double threshold; // extra seconds before a late tick counts as a gap
    bool started;
    struct gap_sample last;
    uint64_t ticks;
    uint64_t gaps;    // suspensions: the app was stopped while the device was awake
    uint64_t sleeps;  // stretches that were device sleep only
    double total;     // sum of suspension durations
    struct gap_record longest; // the longest suspension
    struct gap_record recent[GAP_HISTORY]; // ring buffer
    size_t recent_count;
    size_t recent_next;
};

void gap_detector_init(struct gap_detector *detector, double interval, double threshold);
// Records a tick. Returns true and fills *gap when the time since the previous
// tick shows a gap (a suspension, or device sleep only: see device_asleep).
// A clock going backwards resets the baseline. Recent gaps include both.
bool gap_detector_tick(struct gap_detector *detector, struct gap_sample now, struct gap_record *gap);
// Copies up to max recent gaps, oldest first; returns the number copied.
size_t gap_detector_recent(const struct gap_detector *detector, struct gap_record *out, size_t max);

// Reads the three clocks.
struct gap_sample gap_sample_now(void);

// Formats a gap as one line without a newline, for example
// "2026-11-30T21:04:05Z 754.2 s (asleep 700.0 s)", or "... 600.0 s (device
// asleep)" for device sleep only. Returns snprintf's result.
int gap_format_record(const struct gap_record *gap, char *buffer, size_t size);
// Formats a wall-clock time as UTC ISO 8601 with a trailing Z.
int gap_format_time(double wall, char *buffer, size_t size);

// Appends "LINE CONTEXT\n" to the log file at path, first renaming the file to
// path.1 when it is larger than max_bytes. Never follows a link at path or
// waits on a FIFO there (see SafeFile.h). Returns 0 or -errno.
int gap_log_append(const char *path, const struct gap_record *gap, const char *context, size_t max_bytes);

// --- Heartbeat thread ---

typedef void (*gap_callback)(const struct gap_record *gap, void *context);
// Starts a detached thread that ticks every interval seconds and calls back on
// each gap (from that thread or from gap_monitor_poke's caller). Only one
// monitor exists per process; later calls return -1.
int gap_monitor_start(double interval, double threshold, gap_callback callback, void *context);
// Ticks now, for example when the app returns to the foreground, so a gap is
// reported at once. Does nothing before gap_monitor_start.
void gap_monitor_poke(void);
// Copies the monitor's detector state. Returns false before gap_monitor_start.
bool gap_monitor_snapshot(struct gap_detector *out);
// Forgets recorded gaps and totals, keeping the baseline.
void gap_monitor_clear(void);

#endif
