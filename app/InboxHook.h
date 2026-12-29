#ifndef INBOX_HOOK_H
#define INBOX_HOOK_H

// The Inbox hook: with the setting "Run the Inbox Hook" on (off by default;
// Settings > Inbox Hook), each file or folder that arrives in ~/Inbox from
// another app (Open in, Copy to Termios, a drop on the terminal) is handed to
// the guest's ~/bin/termios-inbox-hook, or, when that is missing, to Termux's
// ~/bin/termux-file-editor, if the file is executable. See docs/FILES.md,
// section "The Inbox hook".
//
// The arrived file's name and content come from another app and are
// untrusted. The hook gets the guest path, under the cleaned name the Inbox
// gave it, as its one argument: an entry of the argument vector, never part
// of a shell string or of typed input. It runs as the user the terminal logs
// in as, with that user's environment, in the home directory, without a
// terminal; standard input is /dev/null and the start of its output goes to
// the session journal's events.log (inbox-hook events). One hook runs at a
// time, at most INBOX_HOOK_QUEUE_MAX wait, and each is stopped after
// INBOX_HOOK_SECONDS. Nothing runs while Linux is not running (the file was
// then not imported either), in safe mode, or with the setting off.

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

#define INBOX_HOOK_QUEUE_MAX 16
#define INBOX_HOOK_SECONDS 60
// Output kept from one run, and the part of it written to events.log.
#define INBOX_HOOK_OUTPUT_LIMIT 4096
#define INBOX_HOOK_EVENT_OUTPUT 300

typedef NS_ENUM(NSInteger, TermiosInboxHookQueued) {
    TermiosInboxHookOff,        // the setting is off: nothing to say
    TermiosInboxHookNone,       // on, but the user has no hook: nothing to say
    TermiosInboxHookWaiting,    // queued
    TermiosInboxHookFull,       // INBOX_HOOK_QUEUE_MAX are already waiting
    TermiosInboxHookSafeMode,   // on, but safe mode is on
};

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
// For InboundFiles.m, on its import queue with a task that may use the guest
// filesystem as current: queues the hook for a path that just landed in the
// Inbox of the user with this home. *hook is set to the hook's guest path
// when one is queued (or refused because the line is full).
TermiosInboxHookQueued inbox_hook_arrived(NSString *path, NSString *home, NSString *_Nullable *_Nullable hook);
#endif

// --- Pure helpers (app/InboxHookPure.m), tested off device by
// tests/guest-commands/app-extras.m ---

// The hooks to look for, in order.
NSArray<NSString *> *inbox_hook_candidates(NSString *home);
// The hook's argument vector: the hook, then the arrived path; nil when
// either is not an absolute path or holds a NUL or a newline.
NSArray<NSString *> *_Nullable inbox_hook_argv(NSString *hook, NSString *path);
// The login environment the hook runs with: PATH, HOME, USER, LOGNAME,
// SHELL, LANG, TERM=dumb, TZ when zone is a usable name, and
// TERMIOS_INBOX_FILE (the same path as the argument).
NSArray<NSString *> *inbox_hook_environment(NSString *home, NSString *user, NSString *_Nullable zone,
        NSString *path);
// The events.log detail for one run: the hook's name, the arrived path,
// how it ended and, cleaned and cut to INBOX_HOOK_EVENT_OUTPUT characters,
// the start of its output.
NSString *inbox_hook_event(NSString *hook, NSString *path, NSInteger status, BOOL timed_out, double seconds,
        NSString *_Nullable output, NSString *_Nullable failure);
// The events.log detail for a file the hook was not run for, since waiting
// were already queued: the path is cleaned as in inbox_hook_event.
NSString *inbox_hook_full_event(NSString *hook, NSString *path, int waiting);
// The line of the notice after a run.
NSString *inbox_hook_notice(NSString *hook, NSString *path, NSInteger status, BOOL timed_out,
        NSString *_Nullable failure);

// The line of waiting hooks: one runs at a time (the caller's serial queue)
// and at most limit wait. Any thread.
@interface TermiosInboxHookLine : NSObject
- (instancetype)initWithLimit:(NSUInteger)limit;
// Takes a place in line; NO when limit are already waiting.
- (BOOL)enter;
// A waiting hook started (or was skipped): its place is free.
- (void)leave;
@property (readonly) NSUInteger waiting;
@property (readonly) unsigned long refused;
@end

NS_ASSUME_NONNULL_END

#endif
