// Unit tests for app/NotifyStore.m; tests/background/run.sh builds and runs
// them on macOS with clang -framework Foundation.

#import <Foundation/Foundation.h>
#import "NotifyStore.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;

#define CHECK(...) do { \
    if (!(__VA_ARGS__)) { \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #__VA_ARGS__); \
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
    NSString *nonce = [NotifyStore newNonce];
    CHECK(nonce.length == 32 && ![nonce isEqualToString:[NotifyStore newNonce]]);
    CHECK([store question:@"q1"] == nil);
    CHECK([store answer:@"q1" nonce:nonce] == nil);
    CHECK([store recordQuestion:@"q1" nonce:nonce options:@[@"yes", @"no"] reply:YES category:@"cat.a" error:&error]);
    NSDictionary *question = [store question:@"q1"];
    CHECK([question[@"options"] isEqual:(@[@"yes", @"no"])]);
    CHECK([question[@"reply"] boolValue]);
    CHECK([question[@"nonce"] isEqualToString:nonce]);
    CHECK([[store categoriesInUse] isEqual:[NSSet setWithObject:@"cat.a"]]);
    CHECK([store answer:@"q1" nonce:nonce] == nil);

    // An answer needs the question's nonce.
    CHECK(![store recordAnswer:@"q1" nonce:@"forged" kind:NotifyAnswerOption value:@"yes" error:&error]);
    CHECK([store recordAnswer:@"q1" nonce:nonce kind:NotifyAnswerOption value:@"yes" error:&error]);
    NSDictionary *answer = [store answer:@"q1" nonce:nonce];
    CHECK([answer[@"kind"] isEqualToString:NotifyAnswerOption]);
    CHECK([answer[@"value"] isEqualToString:@"yes"]);
    CHECK([NotifyStore exitStatusForAnswer:answer] == 0);
    CHECK([store answer:@"q1" nonce:@"other"] == nil);

    // A later answer replaces the earlier one.
    CHECK([store recordAnswer:@"q1" nonce:nonce kind:NotifyAnswerReply value:@"ship it\nnow" error:&error]);
    CHECK([[store answer:@"q1" nonce:nonce][@"value"] isEqualToString:@"ship it\nnow"]);
    CHECK([NotifyStore exitStatusForAnswer:@{@"kind": NotifyAnswerDismiss}] == 1);
    CHECK([NotifyStore exitStatusForAnswer:@{@"kind": NotifyAnswerOpen}] == 1);
    CHECK([NotifyStore exitStatusForAnswer:@{@"kind": @5}] == 1);
    CHECK([NotifyStore exitStatusForAnswer:@{}] == 1);

    // Asking again with the same id: new nonce, no answer, the old waiter's
    // nonce no longer matches anything.
    NSString *second = [NotifyStore newNonce];
    CHECK([store recordQuestion:@"q1" nonce:second options:@[@"ok"] reply:NO category:@"cat.b" error:&error]);
    CHECK([store answer:@"q1" nonce:second] == nil);
    CHECK([store answer:@"q1" nonce:nonce] == nil);
    CHECK(![store recordAnswer:@"q1" nonce:nonce kind:NotifyAnswerOption value:@"yes" error:&error]);
    // remove with a stale nonce leaves the newer question alone.
    [store remove:@"q1" nonce:nonce];
    CHECK([store question:@"q1"] != nil);

    // No answer without a question.
    CHECK(![store recordAnswer:@"orphan" nonce:nonce kind:NotifyAnswerDismiss value:nil error:&error]);

    // Invalid ids never touch the file system.
    CHECK(![store recordQuestion:@"../x" nonce:nonce options:@[] reply:NO category:nil error:&error]);
    CHECK([store answer:@"../x" nonce:nonce] == nil);

    // Hostile records: wrong types, a link, a FIFO, a huge file.
    NSString *answerPath = [directory stringByAppendingPathComponent:@"q1.answer.json"];
    [[NSString stringWithFormat:@"{\"nonce\":\"%@\",\"kind\":5,\"value\":[]}", second]
            writeToFile:answerPath atomically:NO encoding:NSUTF8StringEncoding error:nil];
    CHECK([store answer:@"q1" nonce:second] == nil);
    [[NSString stringWithFormat:@"{\"nonce\":\"%@\",\"kind\":\"option\",\"value\":7}", second]
            writeToFile:answerPath atomically:NO encoding:NSUTF8StringEncoding error:nil];
    CHECK([[store answer:@"q1" nonce:second][@"value"] isEqualToString:@""]);
    unlink(answerPath.fileSystemRepresentation);
    CHECK(mkfifo(answerPath.fileSystemRepresentation, 0600) == 0);
    CHECK([store answer:@"q1" nonce:second] == nil); // returns at once
    unlink(answerPath.fileSystemRepresentation);
    NSString *outside = [directory stringByAppendingPathComponent:@"outside"];
    [@"x" writeToFile:outside atomically:NO encoding:NSUTF8StringEncoding error:nil];
    CHECK(symlink(outside.fileSystemRepresentation, answerPath.fileSystemRepresentation) == 0);
    CHECK([store answer:@"q1" nonce:second] == nil);
    // Writing an answer replaces the link instead of following it.
    CHECK([store recordAnswer:@"q1" nonce:second kind:NotifyAnswerOption value:@"ok" error:&error]);
    CHECK([[NSString stringWithContentsOfFile:outside encoding:NSUTF8StringEncoding error:nil] isEqualToString:@"x"]);
    unlink(answerPath.fileSystemRepresentation);
    int fd = open(answerPath.fileSystemRepresentation, O_WRONLY | O_CREAT, 0600);
    CHECK(fd >= 0 && ftruncate(fd, 100L * 1024 * 1024) == 0);
    close(fd);
    CHECK([store answer:@"q1" nonce:second] == nil);

    [store remove:@"q1" nonce:nil];
    CHECK([store question:@"q1"] == nil);

    // Questions still waiting for an answer, oldest first.
    NSString *nonce_a = [NotifyStore newNonce], *nonce_b = [NotifyStore newNonce];
    CHECK([store recordQuestion:@"wait-a" nonce:nonce_a options:@[@"yes"] reply:NO category:nil error:&error]);
    CHECK([store recordQuestion:@"wait-b" nonce:nonce_b options:@[] reply:YES category:nil error:&error]);
    NSArray<NSDictionary *> *waiting = [store unansweredQuestions:10];
    CHECK(waiting.count == 2 && [waiting[0][@"nonce"] isEqual:nonce_a] && [waiting[1][@"id"] isEqual:@"wait-b"]);
    CHECK([store unansweredQuestions:1].count == 1);
    CHECK([store recordAnswer:@"wait-a" nonce:nonce_a kind:NotifyAnswerOption value:@"yes" error:&error]);
    waiting = [store unansweredQuestions:10];
    CHECK(waiting.count == 1 && [waiting[0][@"id"] isEqual:@"wait-b"]);
    [store remove:@"wait-a" nonce:nil];
    [store remove:@"wait-b" nonce:nil];
    CHECK([store unansweredQuestions:10].count == 0);

    // Pruning by age, and of anything that is not a regular file.
    CHECK([store recordQuestion:@"q2" nonce:second options:@[] reply:YES category:nil error:&error]);
    CHECK(symlink("/tmp", [directory stringByAppendingPathComponent:@"planted.json"].fileSystemRepresentation) == 0);
    CHECK([store pruneOlderThan:3600 now:NSDate.date] == 1); // the link
    CHECK(access("/tmp", F_OK) == 0);
    CHECK([store pruneOlderThan:3600 now:[NSDate dateWithTimeIntervalSinceNow:7200]] >= 1);
    CHECK([store question:@"q2"] == nil);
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
