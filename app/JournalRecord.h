#ifndef JOURNAL_RECORD_H
#define JOURNAL_RECORD_H

// The previous run's journal record: loading it safely and judging how that
// run ended. Foundation only, so it is unit-tested on macOS with hostile
// files. The record lives in the app's private state directory, which the
// guest cannot reach, but it is still treated as untrusted: a crash while
// reading it would repeat at every launch.

#import <Foundation/Foundation.h>

#define JOURNAL_RECORD_LIMIT (256 * 1024)
#define JOURNAL_RECORD_DEPTH 16

// Reads DIRECTORY/NAME and returns a dictionary that holds only the known
// fields with the expected types, or nil when there is no usable record.
// Never blocks and never follows a link. A file that is not a regular file
// is removed; one that is too large, too deeply nested, not JSON or not an
// object is renamed to NAME.bad-SECONDS for diagnosis. *problem (optional)
// then says what was wrong.
NSDictionary *journal_record_load(NSString *directory, NSString *name, NSString **problem);

// Turns a record from journal_record_load into the last-exit summary:
// "reason" (precise), "summary" (a short phrase for people), "clean",
// "last_seen" and the record's fields that help diagnosis. boot_time is the
// system's boot time in seconds since the epoch, version the running app's.
NSDictionary *journal_record_classify(NSDictionary *previous, double boot_time, NSString *version);

#endif
