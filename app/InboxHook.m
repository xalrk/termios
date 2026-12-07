// The Inbox hook: see InboxHook.h. The pure parts are in InboxHookPure.m.

#import "InboxHook.h"

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import "GuestPolicy.h"
#import "InboundFiles.h"
#import "KeepAliveInternal.h"
#import "ShortcutsRun.h"
#import "UserPreferences.h"
#include <sys/stat.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/stat.h"

static TermiosInboxHookLine *hook_line(void) {
    static TermiosInboxHookLine *line;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        line = [[TermiosInboxHookLine alloc] initWithLimit:INBOX_HOOK_QUEUE_MAX];
    });
    return line;
}

// Serial: one hook at a time.
static dispatch_queue_t hook_queue(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = dispatch_queue_create("app.termios.inbox-hook",
                dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
    });
    return queue;
}

static bool setting_on(void) {
    return UserPreferences.shared.runInboxHook;
}

// The first candidate that is a file (after links) with an execute bit,
// looked up as the current task.
static NSString *find_hook(NSString *home) {
    for (NSString *candidate in inbox_hook_candidates(home)) {
        struct statbuf info;
        if (generic_statat(AT_PWD, candidate.fileSystemRepresentation, &info, true) == 0 &&
                (info.mode & S_IFMT) == S_IFREG && (info.mode & 0111))
            return candidate;
    }
    return nil;
}

static void run_hook(NSString *hook, NSString *path) {
    NSString *failure = nil;
    TermiosRunResult *result = nil;
    NSTimeInterval start = NSProcessInfo.processInfo.systemUptime;
    NSArray<NSString *> *argv = inbox_hook_argv(hook, path);
    if (!setting_on()) {
        failure = @"the setting was turned off";
    } else if (guest_policy_safe_mode()) {
        failure = @"safe mode is on";
    } else if (argv == nil) {
        failure = @"the path cannot be passed";
    } else {
        NSError *error = nil;
        NSString *zone = NSTimeZone.localTimeZone.name;
        result = termios_run_program(argv, ^NSArray<NSString *> *(NSString *home, NSString *user) {
            return inbox_hook_environment(home, user, zone, path);
        }, INBOX_HOOK_SECONDS, INBOX_HOOK_OUTPUT_LIMIT, &error);
        if (result == nil)
            failure = error.localizedDescription ?: @"unknown error";
    }
    NSInteger status = result != nil ? result.exitStatus : -1;
    BOOL timedOut = result.timedOut;
    journal_event(@"inbox-hook", inbox_hook_event(hook, path, status, timedOut,
            NSProcessInfo.processInfo.systemUptime - start, result.standardOutput, failure));
    NSString *notice = inbox_hook_notice(hook, path, status, timedOut, failure);
    dispatch_async(dispatch_get_main_queue(), ^{
        inbound_files_show_notice(notice);
    });
}

TermiosInboxHookQueued inbox_hook_arrived(NSString *path, NSString *home, NSString **hook_out) {
    if (!setting_on())
        return TermiosInboxHookOff;
    if (guest_policy_safe_mode())
        return TermiosInboxHookSafeMode;
    NSString *hook = find_hook(home);
    if (hook == nil)
        return TermiosInboxHookNone;
    if (hook_out != NULL)
        *hook_out = hook;
    TermiosInboxHookLine *line = hook_line();
    if (![line enter]) {
        journal_event(@"inbox-hook", [NSString stringWithFormat:@"%@ %@: not run, %d already waiting",
                hook.lastPathComponent, path, INBOX_HOOK_QUEUE_MAX]);
        return TermiosInboxHookFull;
    }
    dispatch_async(hook_queue(), ^{
        [line leave];
        run_hook(hook, path);
    });
    return TermiosInboxHookWaiting;
}

#endif
