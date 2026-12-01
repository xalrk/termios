// termios-share and termios-open-in: hand guest text and files to other apps.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <string.h>
#import "GuestCommandsSupport.h"

#define SHARE_TEXT_LIMIT ((size_t) 16 << 20)
#define SHEET_CHECK_SECONDS 0.5
#define OPEN_IN_SEND_GRACE_SECONDS 10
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
        dprintf(stdout_fd, "usage: %s [-t TITLE] [FILE...]\n"
                "Shares the files, or text read from stdin, with the system share sheet.\n", name);
        return 0;
    }
    NSString *title = nil;
    int first = 1;
    if (first < argc && strcmp(argv[first], "-t") == 0) {
        if (first + 1 >= argc) {
            dprintf(stderr_fd, "usage: %s [-t TITLE] [FILE...]\n", name);
            return GUEST_EXIT_USAGE;
        }
        title = guest_string(argv[first + 1]);
        first += 2;
    }
    if (first < argc && strcmp(argv[first], "--") == 0)
        first++;
    @autoreleasepool {
        NSMutableArray *items = [NSMutableArray array];
        NSMutableArray<NSURL *> *copies = [NSMutableArray array];
        if (first >= argc) {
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
        for (int i = first; i < argc; i++) {
            NSString *error = nil;
            NSURL *copy = guest_copy_to_temporary(argv[i], &error);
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

        int status = guest_run_ui(0, ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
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
        });
        for (NSURL *copy in copies)
            guest_remove_temporary(copy);
        if (status == GUEST_EXIT_BACKGROUND)
            dprintf(stderr_fd, "%s: TermiOS is not in the foreground\n", name);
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

- (void)documentInteractionControllerDidDismissOpenInMenu:(UIDocumentInteractionController *)controller {
    if (!self.sending) {
        self.finish(1);
        [self end];
        return;
    }
    // Sending has started; report success even if the end is never signalled,
    // and keep the copy long enough for the receiving app to read it.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, OPEN_IN_SEND_GRACE_SECONDS * NSEC_PER_SEC),
            dispatch_get_main_queue(), ^{
        self.finish(0);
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
        dprintf(stdout_fd, "usage: %s FILE\nOffers to open the file in another app.\n", name);
        return 0;
    }
    if (argc != 2) {
        dprintf(stderr_fd, "usage: %s FILE\n", name);
        return GUEST_EXIT_USAGE;
    }
    @autoreleasepool {
        NSString *error = nil;
        NSURL *copy = guest_copy_to_temporary(argv[1], &error);
        if (copy == nil) {
            dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
            return GUEST_EXIT_USAGE;
        }
        __block BOOL presented = YES;
        int status = guest_run_ui(0, ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
            TermiosOpenInSession *session = [TermiosOpenInSession new];
            session.file = copy;
            session.finish = finish;
            session.controller = [UIDocumentInteractionController interactionControllerWithURL:copy];
            session.controller.delegate = session;
            if (open_in_sessions == nil)
                open_in_sessions = [NSMutableSet set];
            [open_in_sessions addObject:session];
            CGRect anchor = CGRectMake(CGRectGetMidX(presenter.view.bounds), CGRectGetMidY(presenter.view.bounds), 0, 0);
            if (![session.controller presentOpenInMenuFromRect:anchor inView:presenter.view animated:YES]) {
                presented = NO;
                finish(1);
                [session end];
            }
            return nil;
        });
        if (status == GUEST_EXIT_BACKGROUND) {
            guest_remove_temporary(copy);
            dprintf(stderr_fd, "%s: TermiOS is not in the foreground\n", name);
        } else if (!presented) {
            dprintf(stderr_fd, "%s: no installed app can open this file\n", name);
        }
        return status;
    }
}

#endif
