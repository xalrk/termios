// Unit tests for app/JournalRecord.m: the launch-path loader must return at
// once and safely for any content of the state directory. tests/background/
// run.sh builds and runs them on macOS with clang -framework Foundation.

#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#import "JournalRecord.h"

static int failures;

#define CHECK(...) do { \
    if (!(__VA_ARGS__)) { \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #__VA_ARGS__); \
        failures++; \
    } \
} while (0)

static NSString *directory;

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double) ts.tv_sec + (double) ts.tv_nsec / 1e9;
}

static NSString *at(NSString *name) {
    return [directory stringByAppendingPathComponent:name];
}

static void put(NSString *text) {
    [NSFileManager.defaultManager removeItemAtPath:at(@"journal.json") error:nil];
    [text writeToFile:at(@"journal.json") atomically:NO encoding:NSUTF8StringEncoding error:nil];
}

static NSUInteger set_aside_count(void) {
    NSUInteger count = 0;
    for (NSString *name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:directory error:nil])
        if ([name hasPrefix:@"journal.json.bad-"])
            count++;
    return count;
}

// Loads and classifies like journal_start does; must never throw.
static NSDictionary *launch_path(NSString **problem) {
    NSDictionary *record = journal_record_load(directory, @"journal.json", problem);
    return journal_record_classify(record, 1000, @"2.6.1 (1)");
}

static void test_missing_and_valid(void) {
    NSString *problem = @"x";
    CHECK(journal_record_load(directory, @"journal.json", &problem) == nil && problem == nil);
    put(@"{\"state\":\"background\",\"clean\":false,\"heartbeat\":5000,\"version\":\"2.6.1 (1)\","
        "\"keepalive\":{\"mode\":\"auto\",\"held\":[\"audio\"]},\"busy_jobs\":[\"make\"],\"memory_warnings\":0}");
    NSDictionary *exit = launch_path(&problem);
    CHECK(problem == nil);
    CHECK([exit[@"summary"] isEqualToString:@"the app was closed while it was kept running in the background"]);
    CHECK([exit[@"interrupted_jobs"] isEqual:@[@"make"]]);
    put(@"{\"state\":\"foreground\",\"heartbeat\":5000,\"version\":\"2.6.1 (1)\",\"memory_warnings\":2}");
    CHECK([launch_path(NULL)[@"summary"] isEqualToString:@"the app ran out of memory"]);
    put(@"{\"clean\":true,\"heartbeat\":5000,\"exit\":\"normal\"}");
    CHECK([launch_path(NULL)[@"summary"] isEqualToString:@"Termios was quit"]);
    put(@"{\"state\":\"background\",\"heartbeat\":500,\"version\":\"2.6.1 (1)\"}");
    CHECK([launch_path(NULL)[@"summary"] isEqualToString:@"the phone restarted"]);
}

static void test_wrong_types(void) {
    // Every field with a wrong type: dropped, never messaged.
    NSArray *records = @[
        @"{\"state\":1}",
        @"{\"clean\":\"yes\",\"state\":[],\"keepalive\":5}",
        @"{\"keepalive\":{\"held\":7,\"mode\":{}},\"busy_jobs\":{\"a\":1}}",
        @"{\"busy_jobs\":[1,null,{},\"ok\"],\"memory_warnings\":\"many\",\"heartbeat\":\"now\"}",
        @"{\"version\":null,\"exit\":[1],\"launched_for\":3}",
        @"{\"keepalive\":{\"held\":[1,2,\"audio\"]},\"state\":\"background\",\"heartbeat\":5000,\"version\":\"2.6.1 (1)\"}",
    ];
    for (NSString *text in records) {
        put(text);
        NSDictionary *exit = nil;
        @try {
            exit = launch_path(NULL);
        } @catch (NSException *exception) {
            fprintf(stderr, "threw for %s: %s\n", text.UTF8String, exception.reason.UTF8String);
            failures++;
        }
        CHECK([exit[@"reason"] isKindOfClass:NSString.class]);
        CHECK([exit[@"summary"] isKindOfClass:NSString.class]);
    }
    put(@"{\"busy_jobs\":[1,null,{},\"ok\"]}");
    CHECK([journal_record_load(directory, @"journal.json", NULL)[@"busy_jobs"] isEqual:@[@"ok"]]);
    // classify also accepts an unchecked dictionary.
    NSDictionary *exit = journal_record_classify(@{@"state": @1, @"keepalive": @"x", @"clean": @"no"}, 0, nil);
    CHECK([exit[@"reason"] isKindOfClass:NSString.class]);
}

static void test_hostile_files(void) {
    double start = now();
    NSString *path = at(@"journal.json");
    NSString *problem = nil;

    // Not an object, not JSON: set aside for diagnosis.
    NSUInteger before = set_aside_count();
    put(@"[1,2,3]");
    CHECK(journal_record_load(directory, @"journal.json", &problem) == nil && problem != nil);
    put(@"{not json");
    CHECK(journal_record_load(directory, @"journal.json", &problem) == nil && problem != nil);
    CHECK(set_aside_count() == before + 2 || set_aside_count() == before + 1); // same second may reuse a name
    CHECK(access(path.fileSystemRepresentation, F_OK) != 0);

    // Deep nesting.
    NSMutableString *deep = [NSMutableString stringWithString:@"{\"a\":"];
    for (int i = 0; i < 50000; i++)
        [deep appendString:@"["];
    put(deep);
    CHECK(journal_record_load(directory, @"journal.json", &problem) == nil && problem != nil);

    // A FIFO: would block a plain read for ever.
    unlink(path.fileSystemRepresentation);
    CHECK(mkfifo(path.fileSystemRepresentation, 0644) == 0);
    CHECK(journal_record_load(directory, @"journal.json", &problem) == nil);
    CHECK(access(path.fileSystemRepresentation, F_OK) != 0); // removed

    // A link to a file elsewhere: not followed, removed.
    NSString *target = at(@"elsewhere.json");
    [@"{\"state\":\"background\"}" writeToFile:target atomically:NO encoding:NSUTF8StringEncoding error:nil];
    CHECK(symlink(target.fileSystemRepresentation, path.fileSystemRepresentation) == 0);
    CHECK(journal_record_load(directory, @"journal.json", &problem) == nil);
    CHECK(access(target.fileSystemRepresentation, F_OK) == 0);
    struct stat st;
    CHECK(lstat(path.fileSystemRepresentation, &st) != 0);

    // A link to a terminal.
    CHECK(symlink("/dev/tty", path.fileSystemRepresentation) == 0);
    CHECK(journal_record_load(directory, @"journal.json", &problem) == nil);

    // 100 MB.
    int fd = open(path.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0 && ftruncate(fd, 100L * 1024 * 1024) == 0);
    close(fd);
    CHECK(journal_record_load(directory, @"journal.json", &problem) == nil && problem != nil);

    // The launch path still classifies (no record) after all of this.
    CHECK([launch_path(NULL)[@"reason"] isEqualToString:@"no record of a previous run"]);
    CHECK(now() - start < 3.0);
}

int main(void) {
    @autoreleasepool {
        directory = [NSTemporaryDirectory() stringByAppendingPathComponent:
                [@"journal-record-" stringByAppendingString:NSUUID.UUID.UUIDString]];
        [NSFileManager.defaultManager createDirectoryAtPath:directory withIntermediateDirectories:YES
                attributes:nil error:nil];
        test_missing_and_valid();
        test_wrong_types();
        test_hostile_files();
        [NSFileManager.defaultManager removeItemAtPath:directory error:nil];
    }
    if (failures != 0) {
        fprintf(stderr, "journal record: %d failures\n", failures);
        return 1;
    }
    printf("journal record: all tests passed\n");
    return 0;
}
