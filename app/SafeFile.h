#ifndef SAFE_FILE_H
#define SAFE_FILE_H

// File access for the app's own state that never blocks and never follows a
// link, whatever was put in the directory: a FIFO, a device, a symbolic link
// or a huge file is refused at once instead of hanging the main thread or
// redirecting a write. Plain C (POSIX), unit-tested on Linux and macOS.
//
// All functions return 0 or a negative errno. ELOOP: a symbolic link; EINVAL:
// not a regular file; EFBIG: larger than the limit.

#include <stdbool.h>
#include <stddef.h>

// Reads a whole regular file of at most limit bytes into a malloc'd buffer
// (NUL-terminated; *length excludes the NUL).
int safe_read(const char *path, size_t limit, char **data, size_t *length);
// Reads the last at most limit bytes of a regular file, starting after the
// first newline in that window when the file is longer (whole lines only).
int safe_read_tail(const char *path, size_t limit, char **data, size_t *length);
// Replaces NAME in directory DIR with the bytes: writes a new file under a
// random temporary name created exclusively, then renames it over NAME (which
// replaces a link or FIFO there rather than following it). DIR itself must be
// a real directory, not a link.
int safe_write_atomic(const char *dir, const char *name, const void *data, size_t length);
// Appends the bytes to a regular file (created if missing) in one write,
// first renaming it to PATH.1 when it is larger than rotate_limit. Refuses a
// link, FIFO or device at PATH.
int safe_append(const char *path, const void *data, size_t length, size_t rotate_limit);
// Removes PATH when it is anything but a regular file or a directory, so a
// planted FIFO or link cannot affect later opens. Returns 1 when it removed
// something, 0 when PATH is fine or missing, or a negative errno.
int safe_clear_special(const char *path);

// True when JSON text nests arrays and objects at most max_depth deep
// (strings are skipped, escapes honoured). Rejects input before a recursive
// parser sees it.
bool safe_json_depth_ok(const char *data, size_t length, int max_depth);

// Counts launches that did not reach their end: increments the counter in
// the file PATH (in DIR) and returns the new value, or a negative errno.
int launch_count_increment(const char *dir, const char *name);
// Clears the counter after a launch got through.
int launch_count_reset(const char *dir, const char *name);

#endif
