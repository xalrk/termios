// termios share, termios open-in and termios sms: hand guest text and files
// to other apps.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <MessageUI/MessageUI.h>
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <string.h>
#import "GuestCommandsSupport.h"
#import "GuestPolicy.h"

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

// --- termios share ---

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
        guest_printf(stdout_fd, "usage: %s [-t TITLE] [-T SECONDS] [FILE...]\n"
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
        guest_printf(stderr_fd, "usage: %s [-t TITLE] [-T SECONDS] [FILE...]\n", name);
        return GUEST_EXIT_USAGE;
    }
    @autoreleasepool {
        NSMutableArray *items = [NSMutableArray array];
        NSMutableArray<NSURL *> *copies = [NSMutableArray array];
        if (count == 0) {
            if (stdin_fd < 0) {
                guest_printf(stderr_fd, "%s: no FILE given and stdin is not readable; pipe text into it\n", name);
                return GUEST_EXIT_USAGE;
            }
            NSData *data = guest_read_fd(stdin_fd, SHARE_TEXT_LIMIT);
            if (data == nil) {
                guest_printf(stderr_fd, "%s: cannot read stdin, or more than 16 MiB\n", name);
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
                guest_printf(stderr_fd, "%s: %s\n", name, error.UTF8String);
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

// --- termios open-in ---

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
        guest_printf(stdout_fd, "usage: %s [-T SECONDS] FILE\nOffers to open the file in another app.\n", name);
        return 0;
    }
    __block double timeout = GUEST_UI_DEFAULT_TIMEOUT;
    char *files[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "T:", ^bool(char option, const char *value) {
        return guest_parse_timeout(value, &timeout);
    }, files);
    if (count != 1) {
        guest_printf(stderr_fd, "usage: %s [-T SECONDS] FILE\n", name);
        return GUEST_EXIT_USAGE;
    }
    @autoreleasepool {
        NSString *error = nil;
        NSURL *copy = guest_copy_to_temporary(files[0], &error);
        if (copy == nil) {
            guest_printf(stderr_fd, "%s: %s\n", name, error.UTF8String);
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
            guest_printf(stderr_fd, "%s: no installed app can open this file\n", name);
        return status;
    }
}

// --- termios sms ---

#define SMS_USAGE "usage: %s -n NUMBER[,NUMBER...] [-T SECONDS] [--] [TEXT...]\n"

@interface TermiosMessageDelegate : NSObject <MFMessageComposeViewControllerDelegate>
@property (copy) void (^finish)(int status);
@property MessageComposeResult result;
@end

@implementation TermiosMessageDelegate

- (void)messageComposeViewController:(MFMessageComposeViewController *)controller
                 didFinishWithResult:(MessageComposeResult)result {
    self.result = result;
    void (^finish)(int) = self.finish;
    self.finish = nil;
    [controller.presentingViewController dismissViewControllerAnimated:YES completion:^{
        if (finish != nil)
            finish(result == MessageComposeResultSent ? 0 : 1);
    }];
}

@end

// Opens the Messages sheet with the recipients and text filled in; the user
// sends it or not. The same permission as opening an sms: link (open.scheme
// with sms listed), asked before anything is shown.
int guest_sms_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        guest_printf(stdout_fd, SMS_USAGE
                "Opens a text message to the numbers with TEXT (or stdin) filled in, for the user to\n"
                "send or cancel; exit 0 when sent, 1 when cancelled or when this device cannot send\n"
                "messages. Up to %d numbers (digits, a leading +, spaces and hyphens) and %d\n"
                "characters. Needs open.scheme with sms in its list, as an sms: link does.\n",
                name, GUEST_SMS_MAX_RECIPIENTS, GUEST_SMS_TEXT_MAX);
        return 0;
    }
    __block const char *numbers_text = NULL;
    __block double timeout = GUEST_UI_DEFAULT_TIMEOUT;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "n:T:", ^bool(char option, const char *value) {
        if (option == 'n')
            numbers_text = value;
        return option != 'T' || guest_parse_timeout(value, &timeout);
    }, positional);
    if (count < 0 || numbers_text == NULL) {
        guest_printf(stderr_fd, SMS_USAGE, name);
        return GUEST_EXIT_USAGE;
    }
    NSString *error = nil;
    NSArray<NSString *> *numbers = guest_sms_recipients(numbers_text, &error);
    if (numbers == nil) {
        guest_printf(stderr_fd, "%s: %s\n", name, error.UTF8String);
        return GUEST_EXIT_USAGE;
    }
    NSString *raw;
    if (count > 0) {
        NSMutableArray<NSString *> *words = [NSMutableArray array];
        for (int i = 0; i < count; i++)
            [words addObject:guest_string(positional[i])];
        raw = [words componentsJoinedByString:@" "];
    } else {
        if (stdin_fd < 0) {
            guest_printf(stderr_fd, "%s: no TEXT given and stdin is not readable\n", name);
            return GUEST_EXIT_USAGE;
        }
        NSData *data = guest_read_fd(stdin_fd, GUEST_SMS_TEXT_MAX * 4 + 1);
        if (data == nil || data.length > GUEST_SMS_TEXT_MAX * 4) {
            guest_printf(stderr_fd, "%s: cannot read stdin, or the text is longer than %d characters\n", name,
                    GUEST_SMS_TEXT_MAX);
            return GUEST_EXIT_USAGE;
        }
        raw = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?:
                [[NSString alloc] initWithData:data encoding:NSISOLatin1StringEncoding];
        if ([raw hasSuffix:@"\n"])
            raw = [raw substringToIndex:raw.length - 1];
    }
    NSString *text = guest_sms_text(raw, &error);
    if (text == nil) {
        guest_printf(stderr_fd, "%s: %s\n", name, error.UTF8String);
        return GUEST_EXIT_USAGE;
    }
    NSString *rows = [NSString stringWithFormat:@"Message to: %@" GUEST_POLICY_ROW "Text: %@",
            [numbers componentsJoinedByString:@", "], guest_clean_line(text, 200)];
    int denied = guest_policy_check_rows(stderr_fd, name, GUEST_CAP_OPEN_SCHEME, "sms", rows.UTF8String);
    if (denied)
        return denied;
    __block BOOL can_send = NO;
    guest_on_main(5, ^{
        can_send = [MFMessageComposeViewController canSendText];
    });
    if (!can_send) {
        guest_printf(stderr_fd, "%s: this device cannot send text messages\n", name);
        return 1;
    }
    TermiosMessageDelegate *delegate = [TermiosMessageDelegate new];
    int status = guest_run_ui(timeout, stderr_fd, name,
            ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
        MFMessageComposeViewController *sheet = [MFMessageComposeViewController new];
        delegate.finish = finish;
        sheet.messageComposeDelegate = delegate;
        sheet.recipients = numbers;
        sheet.body = text;
        [presenter presentViewController:sheet animated:YES completion:nil];
        return sheet;
    }, NULL);
    if (status == 0)
        guest_printf(stderr_fd, "%s: sent\n", name);
    else if (status == 1)
        guest_printf(stderr_fd, "%s: %s\n", name, delegate.result == MessageComposeResultFailed ?
                "the message could not be sent" : "cancelled; nothing was sent");
    return status;
}

#endif
