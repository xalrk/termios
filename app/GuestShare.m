// termios-share and termios-open-in: hand guest text and files to other apps.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <string.h>
#import "GuestCommandsSupport.h"

#define SHARE_TEXT_LIMIT ((size_t) 16 << 20)
#define SHEET_CHECK_SECONDS 0.5
#define OPEN_IN_DECIDE_SECONDS 1.0
#define OPEN_IN_CLEANUP_SECONDS 60

static void anchor_popover(UIPopoverPresentationController *popover, UIViewController *presenter) {
    // Required on iPad; ignored where the sheet is not a popover.
    popover.sourceView = presenter.view;
    popover.sourceRect = CGRectMake(CGRectGetMidX(presenter.view.bounds), CGRectGetMidY(presenter.view.bounds), 0, 0);
    popover.permittedArrowDirections = 0;
}

// --- termios-share ---

@interface TermiosShareItem : NSObject <UIActivityItemSource>
@property id item;
@property NSString *subject;
@end

@implementation TermiosShareItem

- (id)activityViewControllerPlaceholderItem:(UIActivityViewController *)controller {
    return self.item;
}

- (id)activityViewController:(UIActivityViewController *)controller itemForActivityType:(UIActivityType)type {
    return self.item;
}

- (NSString *)activityViewController:(UIActivityViewController *)controller subjectForActivityType:(UIActivityType)type {
    return self.subject ?: @"";
}

@end

int guest_share_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s [-t TITLE] [-T SECONDS] [FILE...]\n"
                "Shares the files, or text read from stdin, with the system share sheet.\n", name);
        return 0;
    }
    __block NSString *title = nil;
    __block double timeout = GUEST_UI_DEFAULT_TIMEOUT;
    char *files[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "t:T:", ^bool(char option, const char *value) {
        if (option == 't')
            title = guest_string(value);
        return option != 'T' || guest_parse_timeout(value, &timeout);
    }, files);
    if (count < 0) {
        dprintf(stderr_fd, "usage: %s [-t TITLE] [-T SECONDS] [FILE...]\n", name);
        return GUEST_EXIT_USAGE;
    }
    // Permission check point: capability "share", target the file names (or
    // "stdin"), after parsing and before any file is read.
    @autoreleasepool {
        NSMutableArray *items = [NSMutableArray array];
        NSMutableArray<NSURL *> *copies = [NSMutableArray array];
        if (count == 0) {
            if (stdin_fd < 0) {
                dprintf(stderr_fd, "%s: no FILE given and stdin is not readable; pipe text into it\n", name);
                return GUEST_EXIT_USAGE;
            }
            NSData *data = guest_read_fd(stdin_fd, SHARE_TEXT_LIMIT);
            if (data == nil) {
                dprintf(stderr_fd, "%s: cannot read stdin, or more than 16 MiB\n", name);
                return 1;
            }
            NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?:
                    [[NSString alloc] initWithData:data encoding:NSISOLatin1StringEncoding];
            TermiosShareItem *item = [TermiosShareItem new];
            item.item = text;
            item.subject = title;
            [items addObject:item];
        }
        for (int i = 0; i < count; i++) {
            NSString *error = nil;
            NSURL *copy = guest_copy_to_temporary(files[i], &error);
            if (copy == nil) {
                dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
                for (NSURL *done in copies)
                    guest_remove_temporary(done);
                return GUEST_EXIT_USAGE;
            }
            [copies addObject:copy];
            TermiosShareItem *item = [TermiosShareItem new];
            item.item = copy;
            item.subject = title;
            [items addObject:item];
        }

        int status = guest_run_ui(timeout, stderr_fd, name,
                ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
            UIActivityViewController *sheet = [[UIActivityViewController alloc] initWithActivityItems:items
                                                                                applicationActivities:nil];
            __weak UIActivityViewController *weakSheet = sheet;
            sheet.completionWithItemsHandler = ^(UIActivityType type, BOOL completed, NSArray *returned, NSError *error) {
                if (completed || type == nil) {
                    finish(completed ? 0 : 1);
                    return;
                }
                // A cancelled share extension may leave the sheet open; finish
                // only once the sheet itself is gone.
                dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (SHEET_CHECK_SECONDS * NSEC_PER_SEC)),
                        dispatch_get_main_queue(), ^{
                    if (weakSheet.presentingViewController == nil)
                        finish(1);
                });
            };
            anchor_popover(sheet.popoverPresentationController, presenter);
            [presenter presentViewController:sheet animated:YES completion:nil];
            return sheet;
        }, NULL);
        for (NSURL *copy in copies)
            guest_remove_temporary(copy);
        return status;
    }
}

// --- termios-open-in ---

@interface TermiosOpenInSession : NSObject <UIDocumentInteractionControllerDelegate>
@property UIDocumentInteractionController *controller;
@property NSURL *file;
@property BOOL sending;
@property BOOL cleaned;
@property (copy) void (^finish)(int);
@end

// Sessions stay alive until the receiving app has the file.
static NSMutableSet<TermiosOpenInSession *> *open_in_sessions;

@implementation TermiosOpenInSession

- (void)end {
    if (!self.cleaned) {
        self.cleaned = YES;
        guest_remove_temporary(self.file);
    }
    [open_in_sessions removeObject:self];
}

- (void)documentInteractionController:(UIDocumentInteractionController *)controller
        willBeginSendingToApplication:(NSString *)application {
    self.sending = YES;
}

- (void)documentInteractionController:(UIDocumentInteractionController *)controller
           didEndSendingToApplication:(NSString *)application {
    self.finish(0);
    [self end];
}

// The menu may close before the sending callbacks arrive, and actions such as
// saving to Files never "send to an application"; so the result is decided a
// moment later, and the copy is kept long enough for any receiver to read it.
- (void)documentInteractionControllerDidDismissOpenInMenu:(UIDocumentInteractionController *)controller {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (OPEN_IN_DECIDE_SECONDS * NSEC_PER_SEC)),
            dispatch_get_main_queue(), ^{
        self.finish(self.sending ? 0 : 1);
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, OPEN_IN_CLEANUP_SECONDS * NSEC_PER_SEC),
            dispatch_get_main_queue(), ^{
        [self end];
    });
}

@end

int guest_open_in_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s [-T SECONDS] FILE\nOffers to open the file in another app.\n", name);
        return 0;
    }
    __block double timeout = GUEST_UI_DEFAULT_TIMEOUT;
    char *files[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "T:", ^bool(char option, const char *value) {
        return guest_parse_timeout(value, &timeout);
    }, files);
    if (count != 1) {
        dprintf(stderr_fd, "usage: %s [-T SECONDS] FILE\n", name);
        return GUEST_EXIT_USAGE;
    }
    // Permission check point: capability "open-in", target the file name,
    // after parsing and before the file is read.
    @autoreleasepool {
        NSString *error = nil;
        NSURL *copy = guest_copy_to_temporary(files[0], &error);
        if (copy == nil) {
            dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
            return GUEST_EXIT_USAGE;
        }
        return guest_open_in_copy(copy, timeout, stderr_fd, name);
    }
}

int guest_open_in_copy(NSURL *copy, double timeout, int stderr_fd, const char *name) {
    @autoreleasepool {
        __block BOOL presented = NO;
        __block TermiosOpenInSession *current_session = nil;
        int status = guest_run_ui(timeout, stderr_fd, name,
                ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
            TermiosOpenInSession *session = [TermiosOpenInSession new];
            session.file = copy;
            session.finish = finish;
            session.controller = [UIDocumentInteractionController interactionControllerWithURL:copy];
            session.controller.delegate = session;
            if (open_in_sessions == nil)
                open_in_sessions = [NSMutableSet set];
            [open_in_sessions addObject:session];
            current_session = session;
            CGRect anchor = CGRectMake(CGRectGetMidX(presenter.view.bounds), CGRectGetMidY(presenter.view.bounds), 0, 0);
            presented = [session.controller presentOpenInMenuFromRect:anchor inView:presenter.view animated:YES];
            if (!presented) {
                finish(1);
                [session end];
            }
            return nil;
        }, NULL);
        if (status == GUEST_EXIT_TIMEOUT || guest_cancelled()) {
            // The menu is not a view controller guest_run_ui can dismiss.
            guest_on_main(2, ^{
                [current_session.controller dismissMenuAnimated:YES];
                [current_session end];
            });
        }
        if (current_session == nil)
            guest_remove_temporary(copy);
        else if (!presented)
            dprintf(stderr_fd, "%s: no installed app can open this file\n", name);
        return status;
    }
}

#endif
