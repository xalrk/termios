// termios clipboard: reads or replaces the text on the iOS clipboard. The
// device /dev/clipboard does the same through file I/O; the command form
// reports a refusal as an exit status instead of an I/O error.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#import "GuestCommandsSupport.h"

// The limit of the clipboard device, so both routes accept the same text.
#define CLIPBOARD_TEXT_LIMIT ((size_t) 8 << 20)

static void write_all(int fd, const char *bytes, size_t length) {
    while (length > 0) {
        ssize_t written = write(fd, bytes, length);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            return;
        bytes += written;
        length -= (size_t) written;
    }
}

static void clipboard_usage(int fd, const char *name) {
    dprintf(fd, "usage: %s get\n       %s set [--] [TEXT...]\n", name, name);
}

int guest_clipboard_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        clipboard_usage(stdout_fd, name);
        dprintf(stdout_fd, "get prints the text on the clipboard (iOS may ask whether TermiOS may paste);\n"
                "set replaces it with TEXT, or with stdin when no TEXT is given.\n");
        return 0;
    }
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "", ^bool(char option, const char *value) {
        return false;
    }, positional);
    const char *action = count > 0 ? positional[0] : "";
    if (count < 0 || (strcmp(action, "get") == 0 ? count != 1 : strcmp(action, "set") != 0)) {
        clipboard_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    @autoreleasepool {
        if (strcmp(action, "get") == 0) {
            // Permission check point: capability "clipboard.read", target the
            // general pasteboard, after parsing and before it is read.
            UIPasteboard *pasteboard = UIPasteboard.generalPasteboard;
            if (!pasteboard.hasStrings)
                return 0;
            NSString *text = pasteboard.string;
            if (text == nil) {
                dprintf(stderr_fd, "%s: pasting was not allowed\n", name);
                return 1;
            }
            // Clipboard text can come from anywhere: no control characters
            // reach a terminal.
            if (guest_stdout_is_terminal())
                text = guest_clean_text(text, false, 0);
            NSData *bytes = [text dataUsingEncoding:NSUTF8StringEncoding];
            write_all(stdout_fd, bytes.bytes, bytes.length);
            return 0;
        }

        NSString *text;
        if (count > 1) {
            NSMutableArray *words = [NSMutableArray array];
            for (int i = 1; i < count; i++)
                [words addObject:guest_string(positional[i])];
            text = [words componentsJoinedByString:@" "];
        } else {
            if (stdin_fd < 0) {
                dprintf(stderr_fd, "%s: no TEXT given and stdin is not readable; pipe text into it\n", name);
                return GUEST_EXIT_USAGE;
            }
            NSData *data = guest_read_fd(stdin_fd, CLIPBOARD_TEXT_LIMIT);
            if (data == nil) {
                dprintf(stderr_fd, "%s: cannot read stdin, or more than 8 MiB\n", name);
                return GUEST_EXIT_USAGE;
            }
            text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
            if (text == nil) {
                dprintf(stderr_fd, "%s: stdin is not UTF-8 text\n", name);
                return GUEST_EXIT_USAGE;
            }
        }
        if ([text lengthOfBytesUsingEncoding:NSUTF8StringEncoding] > CLIPBOARD_TEXT_LIMIT) {
            dprintf(stderr_fd, "%s: more than 8 MiB of text\n", name);
            return GUEST_EXIT_USAGE;
        }
        // Permission check point: capability "clipboard.write", target the
        // general pasteboard, after the text is read and before it is set.
        UIPasteboard.generalPasteboard.string = text;
    }
    return 0;
}

#endif
