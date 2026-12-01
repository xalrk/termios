// Loading and classifying the previous run's journal record (see JournalRecord.h).

#import "JournalRecord.h"
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "SafeFile.h"

#define MAX_TEXT 200
#define MAX_JOBS 64

static NSString *text_value(id value) {
    if (![value isKindOfClass:NSString.class])
        return nil;
    NSString *text = value;
    return text.length <= MAX_TEXT ? text : [text substringToIndex:MAX_TEXT];
}

static NSNumber *number_value(id value) {
    if (![value isKindOfClass:NSNumber.class])
        return nil;
    double number = [value doubleValue];
    return isfinite(number) ? value : nil;
}

static NSArray<NSString *> *text_list(id value) {
    if (![value isKindOfClass:NSArray.class])
        return nil;
    NSMutableArray *list = [NSMutableArray array];
    for (id item in value) {
        NSString *text = text_value(item);
        if (text != nil && list.count < MAX_JOBS)
            [list addObject:text];
    }
    return list;
}

// Copies only the fields this file knows, with their types checked.
static NSDictionary *sanitize(NSDictionary *raw) {
    NSMutableDictionary *record = [NSMutableDictionary dictionary];
    for (NSString *key in @[@"launch", @"heartbeat", @"pid", @"memory_warnings", @"available_memory",
            @"journal_version"]) {
        NSNumber *number = number_value(raw[key]);
        if (number != nil)
            record[key] = number;
    }
    for (NSString *key in @[@"state", @"version", @"exit", @"launched_for"]) {
        NSString *text = text_value(raw[key]);
        if (text != nil)
            record[key] = text;
    }
    if (number_value(raw[@"clean"]) != nil)
        record[@"clean"] = @([raw[@"clean"] boolValue]);
    NSArray *jobs = text_list(raw[@"busy_jobs"]);
    if (jobs != nil)
        record[@"busy_jobs"] = jobs;
    if ([raw[@"keepalive"] isKindOfClass:NSDictionary.class]) {
        NSDictionary *keepalive = raw[@"keepalive"];
        NSMutableDictionary *copy = [NSMutableDictionary dictionary];
        if (text_value(keepalive[@"mode"]) != nil)
            copy[@"mode"] = text_value(keepalive[@"mode"]);
        if (number_value(keepalive[@"on"]) != nil)
            copy[@"on"] = @([keepalive[@"on"] boolValue]);
        copy[@"held"] = text_list(keepalive[@"held"]) ?: @[];
        record[@"keepalive"] = copy;
    }
    return record;
}

static void set_aside(NSString *path, NSString *reason, NSString **problem) {
    NSString *aside = [path stringByAppendingFormat:@".bad-%ld", (long) time(NULL)];
    // rename never follows a link at either name.
    rename(path.fileSystemRepresentation, aside.fileSystemRepresentation);
    if (problem != NULL)
        *problem = [NSString stringWithFormat:@"%@; kept as %@", reason, aside.lastPathComponent];
}

NSDictionary *journal_record_load(NSString *directory, NSString *name, NSString **problem) {
    if (problem != NULL)
        *problem = nil;
    NSString *path = [directory stringByAppendingPathComponent:name];
    char *bytes = NULL;
    size_t length = 0;
    int err = safe_read(path.fileSystemRepresentation, JOURNAL_RECORD_LIMIT, &bytes, &length);
    if (err == -ENOENT)
        return nil;
    if (err == -ELOOP || err == -EINVAL) {
        safe_clear_special(path.fileSystemRepresentation);
        if (problem != NULL)
            *problem = @"the record was not a regular file and was removed";
        return nil;
    }
    if (err == -EFBIG) {
        set_aside(path, @"the record was too large", problem);
        return nil;
    }
    if (err != 0) {
        if (problem != NULL)
            *problem = [NSString stringWithFormat:@"the record could not be read (%s)", strerror(-err)];
        return nil;
    }
    bool shallow = safe_json_depth_ok(bytes, length, JOURNAL_RECORD_DEPTH);
    NSData *data = [NSData dataWithBytesNoCopy:bytes length:length freeWhenDone:YES];
    if (!shallow) {
        set_aside(path, @"the record was nested too deeply", problem);
        return nil;
    }
    id object = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if (![object isKindOfClass:NSDictionary.class]) {
        set_aside(path, @"the record was not a JSON object", problem);
        return nil;
    }
    return sanitize(object);
}

static NSString *iso_time(double wall) {
    time_t seconds = (time_t) wall;
    struct tm tm;
    if (gmtime_r(&seconds, &tm) == NULL)
        return @"?";
    return [NSString stringWithFormat:@"%04d-%02d-%02dT%02d:%02d:%02dZ", tm.tm_year + 1900, tm.tm_mon + 1,
            tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec];
}

NSDictionary *journal_record_classify(NSDictionary *previous, double boot_time, NSString *version) {
    if (previous == nil)
        return @{@"reason": @"no record of a previous run"};
    // Accept unchecked input too: only typed values are used below.
    previous = sanitize(previous);
    NSMutableDictionary *result = [NSMutableDictionary dictionary];
    for (NSString *key in @[@"launch", @"heartbeat", @"state", @"version", @"keepalive", @"busy_jobs",
            @"memory_warnings", @"available_memory", @"exit", @"launched_for"]) {
        if (previous[key] != nil)
            result[key] = previous[key];
    }
    double heartbeat = [previous[@"heartbeat"] doubleValue];
    bool clean = [previous[@"clean"] boolValue];
    result[@"last_seen"] = iso_time(heartbeat);
    result[@"clean"] = @(clean);
    NSString *state = previous[@"state"] ?: @"";
    bool memory = [previous[@"memory_warnings"] integerValue] > 0;
    NSArray *held = previous[@"keepalive"][@"held"] ?: @[];
    // reason: precise, for last-exit.json; summary: a short phrase for people,
    // such as the terminal's note about the previous session.
    NSString *reason, *summary;
    if (clean) {
        reason = [NSString stringWithFormat:@"exited (%@)", previous[@"exit"] ?: @"normal"];
        summary = @"Termios was quit";
    } else if (boot_time > heartbeat + 1) {
        reason = @"the device restarted or shut down";
        summary = @"the phone restarted";
    } else if (version != nil && ![previous[@"version"] isEqual:version]) {
        reason = @"the app was updated or reinstalled";
        summary = @"Termios was updated";
    } else if ([state isEqualToString:@"background"]) {
        if (memory) {
            reason = @"terminated in the background, probably for memory";
            summary = @"iOS closed the app in the background to free memory";
        } else if (held.count > 0) {
            reason = @"terminated in the background while kept alive (closed from the app switcher, "
                    "memory or the system)";
            summary = @"the app was closed while it was kept running in the background";
        } else {
            reason = @"terminated while suspended in the background (closed from the app switcher, or "
                    "the system reclaimed it)";
            summary = @"iOS closed the app while it was in the background";
        }
    } else if ([state isEqualToString:@"launching"]) {
        reason = @"terminated during startup";
        summary = @"the app stopped while starting";
    } else {
        reason = memory ? @"terminated in the foreground, probably for memory" :
                @"terminated in the foreground (crash, watchdog or memory limit)";
        summary = memory ? @"the app ran out of memory" : @"the app stopped unexpectedly";
    }
    result[@"reason"] = reason;
    result[@"summary"] = summary;
    NSArray *busy = previous[@"busy_jobs"];
    if (busy.count > 0)
        result[@"interrupted_jobs"] = busy;
    return result;
}
