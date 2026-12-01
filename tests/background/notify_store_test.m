// Unit tests for app/NotifyStore.m; tests/background/run.sh builds and runs
// them on macOS with clang -framework Foundation.

#import <Foundation/Foundation.h>
#import "NotifyStore.h"

static int failures;

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition); \
        failures++; \
    } \
} while (0)

static void test_identifiers(void) {
    CHECK([NotifyStore validIdentifier:@"build-42"]);
    CHECK([NotifyStore validIdentifier:@"a.b_c"]);
    CHECK(![NotifyStore validIdentifier:@""]);
    CHECK(![NotifyStore validIdentifier:@".hidden"]);
    CHECK(![NotifyStore validIdentifier:@"../etc"]);
    CHECK(![NotifyStore validIdentifier:@"a/b"]);
    CHECK(![NotifyStore validIdentifier:@"space here"]);
    CHECK(![NotifyStore validIdentifier:[@"" stringByPaddingToLength:65 withString:@"x" startingAtIndex:0]]);

    CHECK([NotifyOptionActionIdentifier(3) isEqualToString:@"termios.option.3"]);
    CHECK(NotifyOptionIndex(@"termios.option.3") == 3);
    CHECK(NotifyOptionIndex(@"termios.option.") == NSNotFound);
    CHECK(NotifyOptionIndex(@"termios.option.x1") == NSNotFound);
    CHECK(NotifyOptionIndex(NotifyReplyActionIdentifier) == NSNotFound);
}

static void test_categories(void) {
    NSString *a = [NotifyStore categoryForOptions:@[@"yes", @"no"] reply:NO authentication:YES];
    NSString *b = [NotifyStore categoryForOptions:@[@"yes", @"no"] reply:NO authentication:YES];
    CHECK([a isEqualToString:b]);
    CHECK([a hasPrefix:@"termios.ask.2.01."]);
    CHECK(![a isEqualToString:[NotifyStore categoryForOptions:@[@"no", @"yes"] reply:NO authentication:YES]]);
    CHECK(![a isEqualToString:[NotifyStore categoryForOptions:@[@"yes", @"no"] reply:YES authentication:YES]]);
    CHECK(![a isEqualToString:[NotifyStore categoryForOptions:@[@"yes", @"no"] reply:NO authentication:NO]]);
    // Label boundaries count: "ab","c" differs from "a","bc".
    CHECK(![[NotifyStore categoryForOptions:@[@"ab", @"c"] reply:NO authentication:NO]
            isEqualToString:[NotifyStore categoryForOptions:@[@"a", @"bc"] reply:NO authentication:NO]]);
}

static void test_store(void) {
    NSString *directory = [NSTemporaryDirectory() stringByAppendingPathComponent:
            [@"notify-store-" stringByAppendingString:NSUUID.UUID.UUIDString]];
    NotifyStore *store = [[NotifyStore alloc] initWithDirectory:directory];
    NSError *error = nil;
    CHECK([store question:@"q1"] == nil);
    CHECK([store answer:@"q1"] == nil);
    CHECK([store recordQuestion:@"q1" options:@[@"yes", @"no"] reply:YES error:&error]);
    NSDictionary *question = [store question:@"q1"];
    CHECK([question[@"options"] isEqual:(@[@"yes", @"no"])]);
    CHECK([question[@"reply"] boolValue]);
    CHECK([store answer:@"q1"] == nil);

    CHECK([store recordAnswer:@"q1" kind:NotifyAnswerOption value:@"yes" error:&error]);
    NSDictionary *answer = [store answer:@"q1"];
    CHECK([answer[@"kind"] isEqualToString:NotifyAnswerOption]);
    CHECK([answer[@"value"] isEqualToString:@"yes"]);
    CHECK([NotifyStore exitStatusForAnswer:answer] == 0);

    // A later answer replaces the earlier one.
    CHECK([store recordAnswer:@"q1" kind:NotifyAnswerReply value:@"ship it\nnow" error:&error]);
    answer = [store answer:@"q1"];
    CHECK([answer[@"value"] isEqualToString:@"ship it\nnow"]);
    CHECK([NotifyStore exitStatusForAnswer:answer] == 0);
    CHECK([NotifyStore exitStatusForAnswer:@{@"kind": NotifyAnswerDismiss}] == 1);
    CHECK([NotifyStore exitStatusForAnswer:@{@"kind": NotifyAnswerOpen}] == 1);
    CHECK([NotifyStore exitStatusForAnswer:@{}] == 1);

    // Asking again with the same id forgets the old answer.
    CHECK([store recordQuestion:@"q1" options:@[@"ok"] reply:NO error:&error]);
    CHECK([store answer:@"q1"] == nil);

    // An answer can arrive for a question asked before a relaunch, or none.
    CHECK([store recordAnswer:@"orphan" kind:NotifyAnswerDismiss value:nil error:&error]);
    CHECK([[store answer:@"orphan"][@"value"] isEqualToString:@""]);

    // Invalid ids never touch the file system.
    CHECK(![store recordQuestion:@"../x" options:@[] reply:NO error:&error]);
    CHECK(![store recordAnswer:@"a/b" kind:NotifyAnswerOption value:@"x" error:&error]);
    CHECK([store answer:@"../x"] == nil);

    [store remove:@"q1"];
    CHECK([store question:@"q1"] == nil);
    CHECK([store answer:@"q1"] == nil);

    // Pruning by age.
    CHECK([store pruneOlderThan:3600 now:NSDate.date] == 0);
    CHECK([store pruneOlderThan:3600 now:[NSDate dateWithTimeIntervalSinceNow:7200]] == 1);
    CHECK([store answer:@"orphan"] == nil);
    [NSFileManager.defaultManager removeItemAtPath:directory error:nil];
}

int main(void) {
    @autoreleasepool {
        test_identifiers();
        test_categories();
        test_store();
    }
    if (failures != 0) {
        fprintf(stderr, "notify store: %d failures\n", failures);
        return 1;
    }
    printf("notify store: all tests passed\n");
    return 0;
}
