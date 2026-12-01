// termios shortcut: runs one of the user's Shortcuts through the documented
// shortcuts://x-callback-url/run-shortcut URL. Shortcuts reports back by
// opening termios://x-callback/shortcut/ID/OUTCOME, adding "result" (the
// shortcut's text output) on success and "errorMessage" on error.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <string.h>
#include "GuestCommands.h"
#import "GuestCommandsSupport.h"
#import "GuestPolicy.h"

#define SHORTCUT_DEFAULT_WAIT 120
// Input travels percent-encoded inside the URL; larger input goes through the
// clipboard (-p).
#define SHORTCUT_INPUT_LIMIT ((size_t) 64 << 10)
#define SHORTCUT_RESULT_LIMIT ((NSUInteger) 1 << 20)

@interface TermiosShortcutWait : NSObject
@property dispatch_semaphore_t done;
@property NSString *outcome;
@property NSString *result;
@property NSString *errorMessage;
@end

@implementation TermiosShortcutWait
@end

// Pending runs by identifier; main thread only.
static NSMutableDictionary<NSString *, TermiosShortcutWait *> *shortcut_waits;

BOOL guest_commands_handle_url(NSURL *url) {
    if (![url.scheme.lowercaseString isEqualToString:@"termios"] || ![url.host isEqualToString:@"x-callback"])
        return NO;
    NSArray<NSString *> *parts = url.pathComponents;
    if (parts.count != 4 || ![parts[1] isEqualToString:@"shortcut"])
        return NO;
    // Only the documented outcomes complete a pending run.
    if (![@[@"success", @"cancel", @"error"] containsObject:parts[3]])
        return YES;
    TermiosShortcutWait *wait = shortcut_waits[parts[2]];
    if (wait == nil)
        return YES; // a run that already timed out
    [shortcut_waits removeObjectForKey:parts[2]];
    wait.outcome = parts[3];
    for (NSURLQueryItem *item in [NSURLComponents componentsWithURL:url resolvingAgainstBaseURL:NO].queryItems) {
        if ([item.name isEqualToString:@"result"])
            wait.result = item.value ?: @"";
        else if ([item.name isEqualToString:@"errorMessage"])
            wait.errorMessage = item.value;
    }
    dispatch_semaphore_signal(wait.done);
    return YES;
}

static void shortcut_usage(int fd, const char *name) {
    dprintf(fd, "usage: %s [-i TEXT | -f FILE | -p] [-w SECONDS] NAME\n", name);
}

int guest_shortcut_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        shortcut_usage(stdout_fd, name);
        dprintf(stdout_fd, "Runs a shortcut and prints its text result. Exit 0 on success, 1 when\n"
                "cancelled, 2 on error, 3 when Termios is not in the foreground, 4 on timeout\n"
                "(default %d s).\n", SHORTCUT_DEFAULT_WAIT);
        return 0;
    }
    __block const char *text = NULL, *file = NULL;
    __block bool clipboard = false;
    __block int inputs = 0;
    __block double seconds = SHORTCUT_DEFAULT_WAIT;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "i:f:w:p", ^bool(char option, const char *value) {
        switch (option) {
            case 'i': text = value; inputs++; return true;
            case 'f': file = value; inputs++; return true;
            case 'p': clipboard = true; inputs++; return true;
            case 'w': return guest_parse_timeout(value, &seconds);
        }
        return false;
    }, positional);
    if (count != 1 || inputs > 1) {
        shortcut_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    const char *shortcut = positional[0];
    @autoreleasepool {
        NSString *input = text != NULL ? guest_string(text) : nil;
        if (file != NULL) {
            NSString *error = nil;
            NSData *data = guest_read_file(file, SHORTCUT_INPUT_LIMIT, &error);
            if (data == nil) {
                dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
                return GUEST_EXIT_USAGE;
            }
            input = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?:
                    [[NSString alloc] initWithData:data encoding:NSISOLatin1StringEncoding];
        }
        if (input != nil && [input lengthOfBytesUsingEncoding:NSUTF8StringEncoding] > SHORTCUT_INPUT_LIMIT) {
            dprintf(stderr_fd, "%s: input larger than 64 KiB; write it to /dev/clipboard and use -p\n", name);
            return GUEST_EXIT_USAGE;
        }
        int denied = guest_policy_check_shortcut(stderr_fd, name, guest_string(shortcut), input);
        if (!denied && clipboard)
            denied = guest_policy_check(stderr_fd, name, GUEST_CAP_CLIPBOARD_READ, "", "input for a Shortcut");
        if (denied)
            return denied;
        NSString *identifier = NSUUID.UUID.UUIDString;
        NSString *callback = [NSString stringWithFormat:@"termios://x-callback/shortcut/%@/", identifier];
        NSMutableString *query = [NSMutableString stringWithFormat:@"name=%@", guest_query_value(guest_string(shortcut))];
        if (clipboard)
            [query appendString:@"&input=clipboard"];
        else if (input != nil)
            [query appendFormat:@"&input=text&text=%@", guest_query_value(input)];
        [query appendFormat:@"&x-success=%@&x-cancel=%@&x-error=%@",
                guest_query_value([callback stringByAppendingString:@"success"]),
                guest_query_value([callback stringByAppendingString:@"cancel"]),
                guest_query_value([callback stringByAppendingString:@"error"])];
        NSURL *url = [NSURL URLWithString:[@"shortcuts://x-callback-url/run-shortcut?" stringByAppendingString:query]];

        TermiosShortcutWait *wait = [TermiosShortcutWait new];
        wait.done = dispatch_semaphore_create(0);
        bool active = guest_foreground(3);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (!active || url == nil) {
                wait.outcome = url == nil ? @"launch" : @"background";
                dispatch_semaphore_signal(wait.done);
                return;
            }
            if (shortcut_waits == nil)
                shortcut_waits = [NSMutableDictionary dictionary];
            shortcut_waits[identifier] = wait;
            [UIApplication.sharedApplication openURL:url options:@{} completionHandler:^(BOOL opened) {
                if (opened || shortcut_waits[identifier] == nil)
                    return;
                [shortcut_waits removeObjectForKey:identifier];
                wait.outcome = @"launch";
                dispatch_semaphore_signal(wait.done);
            }];
        });
        if (!guest_wait(wait.done, seconds)) {
            guest_on_main(5, ^{
                [shortcut_waits removeObjectForKey:identifier];
            });
            // The callback may have arrived while the entry was being removed.
            if (dispatch_semaphore_wait(wait.done, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_MSEC)) != 0) {
                if (guest_cancelled())
                    return 1;
                dprintf(stderr_fd, "%s: no answer from Shortcuts within %g s\n", name, seconds);
                return GUEST_EXIT_TIMEOUT;
            }
        }
        NSString *outcome = wait.outcome;
        if ([outcome isEqualToString:@"background"]) {
            dprintf(stderr_fd, "%s: Termios is not in the foreground\n", name);
            return GUEST_EXIT_BACKGROUND;
        }
        if ([outcome isEqualToString:@"success"]) {
            // The result is the shortcut's output, possibly fetched from
            // anywhere: limited in size, and without control characters when
            // it goes to a terminal.
            NSString *result = wait.result;
            NSData *bytes = [result dataUsingEncoding:NSUTF8StringEncoding];
            if (bytes.length > SHORTCUT_RESULT_LIMIT) {
                dprintf(stderr_fd, "%s: result larger than 1 MiB; printing the first 1 MiB\n", name);
                result = [[NSString alloc] initWithData:[bytes subdataWithRange:NSMakeRange(0, SHORTCUT_RESULT_LIMIT)]
                                               encoding:NSUTF8StringEncoding] ?: @"";
            }
            if (guest_stdout_is_terminal())
                result = guest_clean_text(result, false, 0);
            if (result.length > 0)
                dprintf(stdout_fd, "%s\n", result.UTF8String);
            return 0;
        }
        if ([outcome isEqualToString:@"cancel"])
            return 1;
        if ([outcome isEqualToString:@"launch"])
            dprintf(stderr_fd, "%s: cannot open the Shortcuts app\n", name);
        else
            dprintf(stderr_fd, "%s: %s\n", name, wait.errorMessage.length > 0 ?
                    guest_clean_text(wait.errorMessage, true, 500).UTF8String : "the shortcut failed");
        return 2;
    }
}

#endif
