// Pure parts of the Inbox hook (InboxHook.h): no guest, no UIKit, so
// tests/guest-commands/app-extras.m tests them on macOS.

#import "InboxHook.h"

static NSString *join(NSString *dir, NSString *name) {
    return [dir hasSuffix:@"/"] ? [dir stringByAppendingString:name] : [NSString stringWithFormat:@"%@/%@", dir, name];
}

NSArray<NSString *> *inbox_hook_candidates(NSString *home) {
    NSString *bin = join(home.length > 0 ? home : @"/", @"bin");
    return @[join(bin, @"termios-inbox-hook"), join(bin, @"termux-file-editor")];
}

static BOOL usable_path(NSString *path) {
    if (![path hasPrefix:@"/"])
        return NO;
    NSCharacterSet *refused = [NSCharacterSet characterSetWithCharactersInString:@"\0\n\r"];
    return [path rangeOfCharacterFromSet:refused].location == NSNotFound;
}

NSArray<NSString *> *inbox_hook_argv(NSString *hook, NSString *path) {
    if (!usable_path(hook) || !usable_path(path))
        return nil;
    return @[hook, path];
}

NSArray<NSString *> *inbox_hook_environment(NSString *home, NSString *user, NSString *zone, NSString *path) {
    NSString *name = user.length > 0 ? user : @"root";
    NSMutableArray<NSString *> *environment = [NSMutableArray arrayWithArray:@[
        [NSString stringWithFormat:@"PATH=%@:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
                join(home.length > 0 ? home : @"/", @"bin")],
        [@"HOME=" stringByAppendingString:home.length > 0 ? home : @"/"],
        [@"USER=" stringByAppendingString:name],
        [@"LOGNAME=" stringByAppendingString:name],
        @"SHELL=/bin/sh",
        @"LANG=C.UTF-8",
        @"TERM=dumb",
        [@"TERMIOS_INBOX_FILE=" stringByAppendingString:path],
    ]];
    NSCharacterSet *zoneCharacters = [NSCharacterSet characterSetWithCharactersInString:
            @"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789/_+-"];
    if (zone.length > 0 && zone.length < 64 && ![zone hasPrefix:@"/"] && ![zone containsString:@".."] &&
            [zone rangeOfCharacterFromSet:zoneCharacters.invertedSet].location == NSNotFound)
        [environment addObject:[@"TZ=" stringByAppendingString:zone]];
    return environment;
}

// Control characters and line breaks as spaces, cut to limit characters.
static NSString *clean(NSString *text, NSUInteger limit) {
    NSMutableString *cleaned = [NSMutableString stringWithCapacity:MIN(text.length, limit)];
    NSCharacterSet *control = NSCharacterSet.controlCharacterSet;
    NSCharacterSet *breaks = NSCharacterSet.newlineCharacterSet;
    [text enumerateSubstringsInRange:NSMakeRange(0, text.length) options:NSStringEnumerationByComposedCharacterSequences
                          usingBlock:^(NSString *piece, NSRange range, NSRange enclosing, BOOL *stop) {
        if (cleaned.length + piece.length > limit) {
            *stop = YES;
            return;
        }
        unichar first = [piece characterAtIndex:0];
        [cleaned appendString:[control characterIsMember:first] || [breaks characterIsMember:first] ? @" " : piece];
    }];
    if (cleaned.length < text.length && text.length > limit)
        [cleaned appendString:@"…"];
    return cleaned;
}

static NSString *ending(NSInteger status, BOOL timed_out, NSString *failure) {
    if (failure.length > 0)
        return [@"not started: " stringByAppendingString:clean(failure, 200)];
    if (timed_out)
        return [NSString stringWithFormat:@"stopped after %d s", INBOX_HOOK_SECONDS];
    if (status < 0)
        return @"ended, status unknown";
    if (status >= 128)
        return [NSString stringWithFormat:@"status %ld (signal %ld)", (long) status, (long) (status - 128)];
    return [NSString stringWithFormat:@"exit %ld", (long) status];
}

NSString *inbox_hook_event(NSString *hook, NSString *path, NSInteger status, BOOL timed_out, double seconds,
        NSString *output, NSString *failure) {
    NSMutableString *detail = [NSMutableString stringWithFormat:@"%@ %@: %@", hook.lastPathComponent,
            clean(path, 300), ending(status, timed_out, failure)];
    if (failure.length == 0)
        [detail appendFormat:@" in %.1f s", seconds];
    NSString *trimmed = [output stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    if (trimmed.length > 0)
        [detail appendFormat:@"; output: %@", clean(trimmed, INBOX_HOOK_EVENT_OUTPUT)];
    return detail;
}

NSString *inbox_hook_full_event(NSString *hook, NSString *path, int waiting) {
    return [NSString stringWithFormat:@"%@ %@: not run, %d already waiting", hook.lastPathComponent, clean(path, 300),
            waiting];
}

NSString *inbox_hook_notice(NSString *hook, NSString *path, NSInteger status, BOOL timed_out, NSString *failure) {
    return [NSString stringWithFormat:@"Inbox hook %@ for %@: %@", clean(hook.lastPathComponent, 60),
            clean(path.lastPathComponent, 120), ending(status, timed_out, failure)];
}

@implementation TermiosInboxHookLine {
    NSUInteger _limit;
    NSUInteger _waiting;
    unsigned long _refused;
}

- (instancetype)initWithLimit:(NSUInteger)limit {
    if (self = [super init])
        _limit = limit;
    return self;
}

- (BOOL)enter {
    @synchronized (self) {
        if (_waiting >= _limit) {
            _refused++;
            return NO;
        }
        _waiting++;
        return YES;
    }
}

- (void)leave {
    @synchronized (self) {
        if (_waiting > 0)
            _waiting--;
    }
}

- (NSUInteger)waiting {
    @synchronized (self) {
        return _waiting;
    }
}

- (unsigned long)refused {
    @synchronized (self) {
        return _refused;
    }
}

@end
