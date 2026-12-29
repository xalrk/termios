// termios permissions: prints the permission policy as JSON, opens the
// native settings, and with test requests turned on in settings, runs one
// request through the broker as a test. It cannot change the policy.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <string.h>
#import "GuestCommandsSupport.h"
#import "GuestPolicy.h"
#import "GuestPolicyViewController.h"
#include "NativeProgram.h"
#include "kernel/native_offload.h"

static void usage(int fd, const char *name) {
    guest_printf(fd, "usage: %s [show]\n"
            "       %s open\n"
            "       %s test CAPABILITY [TARGET [DETAIL]]\n"
            "Prints what Linux programs may do on this device as JSON, or opens the settings.\n"
            "test asks the broker as a real request would, granting nothing; it works only while\n"
            "Test Requests is on in Settings, Permissions. Exit status 5 means denied by policy.\n",
            name, name, name);
}

static int test_main(int argc, char **argv, int stdout_fd, int stderr_fd, const char *name) {
    if (argc < 3 || argc > 5) {
        usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    int capability = guest_capability_from_id(argv[2]);
    if (capability < 0) {
        guest_printf(stderr_fd, "%s: unknown capability '%s'\n", name, argv[2]);
        return GUEST_EXIT_USAGE;
    }
    const char *target = argc >= 4 ? argv[3] : "";
    const char *detail = argc >= 5 ? argv[4] : NULL;
    bool prompted = false;
    int status = guest_policy_test_request(capability, target, detail, &prompted);
    @autoreleasepool {
        guest_print_json(stdout_fd, @{
            @"capability": @(guest_capability_get(capability)->id),
            @"target": guest_string(target),
            @"allowed": status == 0 ? @YES : @NO,
            @"prompted": @(prompted),
            @"reason": status == 0 ? [NSNull null] : guest_string(guest_policy_last_denial()),
        });
    }
    return status;
}

static int open_main(int stderr_fd, const char *name) {
    // In safe mode the settings open only from Termios's own screens.
    if (guest_policy_safe_mode()) {
        guest_printf(stderr_fd, "%s: safe mode is on; open the settings from Termios (Settings, Permissions)\n", name);
        return GUEST_EXIT_DENIED;
    }
    return guest_run_ui(GUEST_UI_DEFAULT_TIMEOUT, stderr_fd, name,
            ^UIViewController *(UIViewController *presenter, void (^finish)(int status)) {
        UIViewController *settings = guest_policy_settings_controller(YES, NO, ^{
            finish(0);
        });
        [presenter presentViewController:settings animated:YES completion:nil];
        return settings;
    }, NULL);
}

int guest_permissions_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        usage(stdout_fd, name);
        return 0;
    }
    const char *action = argc >= 2 ? argv[1] : "show";
    if (strcmp(action, "show") == 0 && argc <= 2) {
        @autoreleasepool {
            guest_print_json(stdout_fd, guest_policy_status());
        }
        return 0;
    }
    if (strcmp(action, "open") == 0 && argc == 2)
        return open_main(stderr_fd, name);
    if (strcmp(action, "test") == 0)
        return test_main(argc, argv, stdout_fd, stderr_fd, name);
    usage(stderr_fd, name);
    return GUEST_EXIT_USAGE;
}

static int permissions_command(void *context, const char *guest_file, int argc, char **argv,
        int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) context;
    (void) guest_file;
    // termios-permissions says "termios permissions" in its messages.
    char name[] = "termios permissions";
    char *saved = argv[0];
    argv[0] = name;
    int status = guest_policy_command_gate("termios-permissions", argc, argv, stderr_fd);
    if (status == 0)
        status = guest_run_cancellable(guest_permissions_main, argc, argv, stdin_fd, stdout_fd, stderr_fd);
    argv[0] = saved;
    return status;
}

void guest_permissions_command_init(void);
void guest_permissions_command_init(void) {
    if (native_offload_add_context_handler("termios-permissions", permissions_command, NULL,
            NATIVE_HANDLER_EXACT_OUTPUT | NATIVE_HANDLER_LOCAL_BIN | NATIVE_HANDLER_GUEST_ARGS) != 0) {
        NSLog(@"guest command: cannot register termios-permissions");
        return;
    }
    native_command_install_stub("termios-permissions");
}

#endif
