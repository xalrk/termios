// termios clipboard: reads or replaces the text or image on the iOS
// clipboard, and lists what it holds. The device /dev/clipboard does the same
// for text through file I/O; the command form reports a refusal as an exit
// status instead of an I/O error.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#import "GuestCommandsSupport.h"
#import "GuestPolicy.h"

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

// Images are read and written up to this size.
#define CLIPBOARD_IMAGE_LIMIT ((size_t) 64 << 20)

static void clipboard_usage(int fd, const char *name) {
    dprintf(fd, "usage: %s get [-t TYPE] [-o FILE]\n"
            "       %s set [-t TYPE] [--] [TEXT... | FILE]\n"
            "       %s types\n", name, name, name);
}

static int write_output(const char *file, int stdout_fd, NSData *bytes, int stderr_fd, const char *name) {
    NSString *error = nil;
    if (file != NULL) {
        if (!guest_write_file(file, bytes, &error)) {
            dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
            return 1;
        }
        return 0;
    }
    write_all(stdout_fd, bytes.bytes, bytes.length);
    return 0;
}

// The image on the pasteboard as PNG: PNG data as it is, any other image
// encoded as PNG. nil when there is none or pasting was refused.
static NSData *pasteboard_png(UIPasteboard *pasteboard) {
    NSData *png = [pasteboard dataForPasteboardType:UTTypePNG.identifier];
    if (png != nil)
        return png;
    UIImage *image = pasteboard.image;
    return image != nil ? UIImagePNGRepresentation(image) : nil;
}

static int clipboard_get(UIPasteboard *pasteboard, enum guest_clip_kind kind, const char *file, int stdout_fd,
        int stderr_fd, const char *name) {
    if (kind == GUEST_CLIP_IMAGE) {
        if (!pasteboard.hasImages) {
            dprintf(stderr_fd, "%s: the clipboard holds no image\n", name);
            return 1;
        }
        NSData *png = pasteboard_png(pasteboard);
        if (png == nil) {
            dprintf(stderr_fd, "%s: pasting was not allowed, or the image cannot be read\n", name);
            return 1;
        }
        return write_output(file, stdout_fd, png, stderr_fd, name);
    }
    if (!pasteboard.hasStrings)
        return file != NULL ? write_output(file, stdout_fd, [NSData data], stderr_fd, name) : 0;
    NSString *text = pasteboard.string;
    if (text == nil) {
        dprintf(stderr_fd, "%s: pasting was not allowed\n", name);
        return 1;
    }
    // Clipboard text can come from anywhere: no control characters
    // reach a terminal.
    if (file == NULL && guest_stdout_is_terminal())
        text = guest_clean_text(text, false, 0);
    return write_output(file, stdout_fd, [text dataUsingEncoding:NSUTF8StringEncoding], stderr_fd, name);
}

static int clipboard_set_image(UIPasteboard *pasteboard, const char *file, int stdin_fd, int stderr_fd,
        const char *name) {
    NSString *error = nil;
    NSData *data;
    if (file != NULL) {
        data = guest_read_file(file, CLIPBOARD_IMAGE_LIMIT, &error);
        if (data == nil) {
            dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
            return GUEST_EXIT_USAGE;
        }
    } else {
        data = stdin_fd >= 0 ? guest_read_fd(stdin_fd, CLIPBOARD_IMAGE_LIMIT) : nil;
        if (data == nil) {
            dprintf(stderr_fd, "%s: cannot read stdin, or more than 64 MiB\n", name);
            return GUEST_EXIT_USAGE;
        }
    }
    NSString *mime = guest_image_magic(data.bytes, data.length);
    UTType *type = mime != nil ? [UTType typeWithMIMEType:mime] : nil;
    if (type == nil || [UIImage imageWithData:data] == nil) {
        dprintf(stderr_fd, "%s: %s is not an image\n", name, file != NULL ? file : "stdin");
        return GUEST_EXIT_USAGE;
    }
    // The bytes as they are, under their own type, so a paste gets the
    // original file.
    pasteboard.items = @[@{type.identifier: data}];
    return 0;
}

int guest_clipboard_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        clipboard_usage(stdout_fd, name);
        dprintf(stdout_fd, "get prints the clipboard's text, or with -t image/png its image as PNG\n"
                "(iOS may ask whether Termios may paste); -o writes FILE instead of stdout.\n"
                "set replaces it with TEXT, or with stdin when no TEXT is given; with -t image/png\n"
                "(any image type) with the image in FILE or stdin.\n"
                "types lists what the clipboard holds: text/plain;charset=utf-8, text/plain, image/png.\n"
                "TYPE is text (the default; also text/plain, UTF8_STRING, STRING) or image/png.\n");
        return 0;
    }
    __block const char *type = NULL, *file = NULL;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "t:o:", ^bool(char option, const char *value) {
        if (option == 't')
            type = value;
        else
            file = value;
        return true;
    }, positional);
    const char *action = count > 0 ? positional[0] : "";
    bool get = strcmp(action, "get") == 0, set = strcmp(action, "set") == 0, types = strcmp(action, "types") == 0;
    enum guest_clip_kind kind = type == NULL ? GUEST_CLIP_TEXT : guest_clipboard_kind(type, set);
    if (count < 0 || !(get || set || types) || ((get || types) && count != 1) || (types && type != NULL) ||
            (file != NULL && !get) || kind == GUEST_CLIP_UNKNOWN || (set && kind == GUEST_CLIP_IMAGE && count > 2)) {
        if (count >= 0 && kind == GUEST_CLIP_UNKNOWN)
            dprintf(stderr_fd, "%s: unsupported type '%s'; use text or image/png\n", name, type);
        clipboard_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    // Asking which types are there tells a program what was copied, so it
    // counts as reading.
    int denied = guest_policy_check(stderr_fd, name, set ? GUEST_CAP_CLIPBOARD_WRITE : GUEST_CAP_CLIPBOARD_READ, "",
            NULL);
    if (denied)
        return denied;
    @autoreleasepool {
        UIPasteboard *pasteboard = UIPasteboard.generalPasteboard;
        if (types) {
            // hasStrings and hasImages do not show the paste prompt.
            for (NSString *line in guest_clipboard_types(pasteboard.hasStrings, pasteboard.hasImages))
                dprintf(stdout_fd, "%s\n", line.UTF8String);
            return 0;
        }
        if (get) {
            if (kind == GUEST_CLIP_IMAGE && file == NULL && guest_stdout_is_terminal()) {
                dprintf(stderr_fd, "%s: stdout is a terminal; redirect it or give -o FILE\n", name);
                return GUEST_EXIT_USAGE;
            }
            return clipboard_get(pasteboard, kind, file, stdout_fd, stderr_fd, name);
        }
        if (kind == GUEST_CLIP_IMAGE)
            return clipboard_set_image(pasteboard, count > 1 ? positional[1] : NULL, stdin_fd, stderr_fd, name);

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
        UIPasteboard.generalPasteboard.string = text;
    }
    return 0;
}

#endif
