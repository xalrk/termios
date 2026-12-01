// termios-shortcut: runs one of the user's Shortcuts through the documented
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

#define SHORTCUT_DEFAULT_WAIT 120
#define SHORTCUT_INPUT_LIMIT ((size_t) 1 << 20)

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

// Encodes everything except unreserved characters, so values may contain
// '&', '=', '?' and complete URLs.
static NSString *query_value(NSString *value) {
    NSCharacterSet *unreserved = [NSCharacterSet characterSetWithCharactersInString:
            @"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~"];
    return [value stringByAddingPercentEncodingWithAllowedCharacters:unreserved];
}

static void shortcut_usage(int fd, const char *name) {
    dprintf(fd, "usage: %s NAME [-i TEXT | -f FILE] [-w SECONDS]\n", name);
}

int guest_shortcut_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        shortcut_usage(stdout_fd, name);
        dprintf(stdout_fd, "Runs a shortcut and prints its text result. Exit 0 on success, 1 when\n"
                "cancelled, 2 on error, 3 when TermiOS is not in the foreground, 4 on timeout\n"
                "(default %d s).\n", SHORTCUT_DEFAULT_WAIT);
        return 0;
    }
    const char *shortcut = NULL, *text = NULL, *file = NULL;
    double seconds = SHORTCUT_DEFAULT_WAIT;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-i") == 0 && i + 1 < argc && text == NULL && file == NULL) {
            text = argv[++i];
        } else if (strcmp(argv[i], "-f") == 0 && i + 1 < argc && text == NULL && file == NULL) {
            file = argv[++i];
        } else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc && guest_parse_seconds(argv[i + 1], &seconds) &&
                seconds > 0) {
            i++;
        } else if (argv[i][0] != '-' && shortcut == NULL) {
            shortcut = argv[i];
        } else {
            shortcut_usage(stderr_fd, name);
            return GUEST_EXIT_USAGE;
        }
    }
    if (shortcut == NULL) {
        shortcut_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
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
        NSString *identifier = NSUUID.UUID.UUIDString;
        NSString *callback = [NSString stringWithFormat:@"termios://x-callback/shortcut/%@/", identifier];
        NSMutableString *query = [NSMutableString stringWithFormat:@"name=%@", query_value(guest_string(shortcut))];
        if (input != nil)
            [query appendFormat:@"&input=text&text=%@", query_value(input)];
        [query appendFormat:@"&x-success=%@&x-cancel=%@&x-error=%@",
                query_value([callback stringByAppendingString:@"success"]),
                query_value([callback stringByAppendingString:@"cancel"]),
                query_value([callback stringByAppendingString:@"error"])];
        NSURL *url = [NSURL URLWithString:[@"shortcuts://x-callback-url/run-shortcut?" stringByAppendingString:query]];

        TermiosShortcutWait *wait = [TermiosShortcutWait new];
        wait.done = dispatch_semaphore_create(0);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (guest_presenter() == nil || url == nil) {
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
            dispatch_sync(dispatch_get_main_queue(), ^{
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
            dprintf(stderr_fd, "%s: TermiOS is not in the foreground\n", name);
            return GUEST_EXIT_BACKGROUND;
        }
        if ([outcome isEqualToString:@"success"]) {
            if (wait.result.length > 0)
                dprintf(stdout_fd, "%s\n", wait.result.UTF8String);
            return 0;
        }
        if ([outcome isEqualToString:@"cancel"])
            return 1;
        if ([outcome isEqualToString:@"launch"])
            dprintf(stderr_fd, "%s: cannot open the Shortcuts app\n", name);
        else
            dprintf(stderr_fd, "%s: %s\n", name, wait.errorMessage.length > 0 ?
                    wait.errorMessage.UTF8String : "the shortcut failed");
        return 2;
    }
}

#endif
