// termios dialog: native alerts for confirmation, text input and choices.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <string.h>
#import "GuestCommandsSupport.h"
#import "GuestPolicy.h"

static void dialog_usage(int fd, const char *name) {
    dprintf(fd, "usage: %s confirm [-T SECONDS] MESSAGE...\n"
            "       %s input [-T SECONDS] [-d DEFAULT] MESSAGE...\n"
            "       %s choose [-T SECONDS] MESSAGE OPTION...\n", name, name, name);
}

int guest_dialog_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dialog_usage(stdout_fd, name);
        dprintf(stdout_fd, "Shows a native alert. Exit 0 for yes or a choice, 1 for no or cancel,\n"
                "3 when Termios is not in the foreground, 4 on timeout (default %d s),\n"
                "6 when another command is showing a sheet or alert.\n", GUEST_UI_DEFAULT_TIMEOUT);
        return 0;
    }
    __block double timeout = GUEST_UI_DEFAULT_TIMEOUT;
    __block const char *initial = NULL;
    char *words[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "T:d:", ^bool(char option, const char *value) {
        if (option == 'd')
            initial = value;
        return option != 'T' || guest_parse_timeout(value, &timeout);
    }, words);
    const char *kind = count > 0 ? words[0] : "";
    bool confirm = strcmp(kind, "confirm") == 0, input = strcmp(kind, "input") == 0;
    bool choose = strcmp(kind, "choose") == 0;
    if (count < 2 || !(confirm || input || choose) || (choose && count < 3) || (initial != NULL && !input)) {
        dialog_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    int denied = guest_policy_dialog_begin(stderr_fd, name);
    if (denied)
        return denied;
    @autoreleasepool {
        NSString *message;
        NSMutableArray<NSString *> *options = [NSMutableArray array];
        if (choose) {
            message = guest_string(words[1]);
            for (int i = 2; i < count; i++)
                [options addObject:guest_string(words[i])];
        } else {
            NSMutableArray<NSString *> *parts = [NSMutableArray array];
            for (int i = 1; i < count; i++)
                [parts addObject:guest_string(words[i])];
            message = [parts componentsJoinedByString:@" "];
        }
        NSString *defaultText = initial != NULL ? guest_string(initial) : nil;
        __block NSString *answer = nil;

        int status = guest_run_ui(timeout, stderr_fd, name,
                ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
            // A fixed title marks the alert as coming from a guest program; the
            // guest's text goes in the body, shortened and without control or
            // bidirectional formatting characters.
            UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"A Linux program asks"
                                                                           message:guest_clean_text(message, true, 500)
                                                                    preferredStyle:UIAlertControllerStyleAlert];
            if (confirm) {
                [alert addAction:[UIAlertAction actionWithTitle:@"No" style:UIAlertActionStyleCancel
                                                        handler:^(UIAlertAction *action) { finish(1); }]];
                UIAlertAction *yes = [UIAlertAction actionWithTitle:@"Yes" style:UIAlertActionStyleDefault
                                                            handler:^(UIAlertAction *action) { finish(0); }];
                // No preferred action: Return must not answer Yes.
                [alert addAction:yes];
            } else if (input) {
                [alert addTextFieldWithConfigurationHandler:^(UITextField *field) {
                    field.text = defaultText;
                }];
                __weak UIAlertController *weakAlert = alert;
                [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel
                                                        handler:^(UIAlertAction *action) { finish(1); }]];
                UIAlertAction *ok = [UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault
                                                           handler:^(UIAlertAction *action) {
                    answer = weakAlert.textFields.firstObject.text ?: @"";
                    finish(0);
                }];
                [alert addAction:ok];
                alert.preferredAction = ok;
            } else {
                for (NSString *option in options) {
                    [alert addAction:[UIAlertAction actionWithTitle:guest_clean_text(option, true, 100)
                                                              style:UIAlertActionStyleDefault
                                                            handler:^(UIAlertAction *action) {
                        answer = option;
                        finish(0);
                    }]];
                }
                [alert addAction:[UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel
                                                        handler:^(UIAlertAction *action) { finish(1); }]];
            }
            [presenter presentViewController:alert animated:YES completion:nil];
            return alert;
        }, NULL);
        guest_policy_dialog_end((status == 1 && !confirm) || status == GUEST_EXIT_TIMEOUT);
        if (status == 0 && answer != nil)
            dprintf(stdout_fd, "%s\n", answer.UTF8String);
        return status;
    }
}

#endif
