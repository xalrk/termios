// termios-dialog: native alerts for confirmation, text input and choices.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <string.h>
#import "GuestCommandsSupport.h"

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
                "3 when TermiOS is not in the foreground, 4 on timeout.\n");
        return 0;
    }
    if (argc < 2) {
        dialog_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    const char *kind = argv[1];
    bool confirm = strcmp(kind, "confirm") == 0, input = strcmp(kind, "input") == 0;
    bool choose = strcmp(kind, "choose") == 0;
    double timeout = 0;
    const char *initial = NULL;
    int first = 2;
    while (first < argc && argv[first][0] == '-') {
        if (strcmp(argv[first], "--") == 0) {
            first++;
            break;
        }
        if (strcmp(argv[first], "-T") == 0 && first + 1 < argc && guest_parse_seconds(argv[first + 1], &timeout)) {
            first += 2;
        } else if (input && strcmp(argv[first], "-d") == 0 && first + 1 < argc) {
            initial = argv[first + 1];
            first += 2;
        } else {
            dialog_usage(stderr_fd, name);
            return GUEST_EXIT_USAGE;
        }
    }
    if (!(confirm || input || choose) || first >= argc || (choose && first + 1 >= argc)) {
        dialog_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    @autoreleasepool {
        NSString *message;
        NSMutableArray<NSString *> *options = [NSMutableArray array];
        if (choose) {
            message = guest_string(argv[first]);
            for (int i = first + 1; i < argc; i++)
                [options addObject:guest_string(argv[i])];
        } else {
            NSMutableArray<NSString *> *words = [NSMutableArray array];
            for (int i = first; i < argc; i++)
                [words addObject:guest_string(argv[i])];
            message = [words componentsJoinedByString:@" "];
        }
        NSString *defaultText = initial != NULL ? guest_string(initial) : nil;
        __block NSString *answer = nil;

        int status = guest_run_ui(timeout, ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
            UIAlertController *alert = [UIAlertController alertControllerWithTitle:message message:nil
                                                                    preferredStyle:UIAlertControllerStyleAlert];
            if (confirm) {
                [alert addAction:[UIAlertAction actionWithTitle:@"No" style:UIAlertActionStyleCancel
                                                        handler:^(UIAlertAction *action) { finish(1); }]];
                UIAlertAction *yes = [UIAlertAction actionWithTitle:@"Yes" style:UIAlertActionStyleDefault
                                                            handler:^(UIAlertAction *action) { finish(0); }];
                [alert addAction:yes];
                alert.preferredAction = yes;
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
                    [alert addAction:[UIAlertAction actionWithTitle:option style:UIAlertActionStyleDefault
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
        });
        if (status == GUEST_EXIT_BACKGROUND)
            dprintf(stderr_fd, "%s: TermiOS is not in the foreground\n", name);
        else if (status == GUEST_EXIT_TIMEOUT)
            dprintf(stderr_fd, "%s: no answer within %g s\n", name, timeout);
        else if (status == 0 && answer != nil)
            dprintf(stdout_fd, "%s\n", answer.UTF8String);
        return status;
    }
}

#endif
