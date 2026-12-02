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
#import "GuestImage.h"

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

// An image pasted from the clipboard is at most this many pixels on its
// longer edge, and a PNG of at most CLIPBOARD_IMAGE_BYTES.
#define CLIPBOARD_IMAGE_EDGE 4096
#define CLIPBOARD_IMAGE_BYTES ((size_t) 64 << 20)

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

// The image on the pasteboard as an upright PNG of at most
// CLIPBOARD_IMAGE_EDGE pixels a side, made by GuestImage.m from the image's
// own bytes (decoded only if its format and size pass the checks there), or
// by UIKit when an app put only an image object there. nil with *error.
static NSData *pasteboard_png(UIPasteboard *pasteboard, NSString **error) {
    NSData *data = [pasteboard dataForPasteboardType:UTTypePNG.identifier];
    for (NSString *type in data == nil ? pasteboard.pasteboardTypes : @[]) {
        UTType *uttype = [UTType typeWithIdentifier:type];
        if ([uttype conformsToType:UTTypeImage] && (data = [pasteboard dataForPasteboardType:type]) != nil)
            break;
    }
    struct guest_image_options options = {GUEST_IMAGE_PNG, CLIPBOARD_IMAGE_EDGE, true};
    if (data != nil) {
        if (data.length > GUEST_IMAGE_INPUT_LIMIT) {
            *error = @"the image on the clipboard is too large";
            return nil;
        }
        CGImageSourceRef source = guest_image_open_data(data, GUEST_IMAGE_FROM_GUEST, error);
        if (source == NULL)
            return nil;
        enum guest_image_format written;
        NSData *png = guest_image_process(source, &options, &written, error);
        CFRelease(source);
        return png;
    }
    UIImage *image = pasteboard.image;
    double width = image.size.width * image.scale, height = image.size.height * image.scale;
    if (image == nil || !(width > 0 && height > 0)) {
        *error = @"pasting was not allowed, or the image cannot be read";
        return nil;
    }
    if (width * height > GUEST_IMAGE_DECODE_PIXEL_LIMIT) {
        *error = @"the image on the clipboard has too many pixels";
        return nil;
    }
    double out_width, out_height;
    guest_image_scaled_size(width, height, CLIPBOARD_IMAGE_EDGE, &out_width, &out_height);
    NSData *png = nil;
    @autoreleasepool {
        // Drawing applies the orientation.
        UIGraphicsImageRendererFormat *format = [UIGraphicsImageRendererFormat preferredFormat];
        format.scale = 1;
        UIGraphicsImageRenderer *renderer = [[UIGraphicsImageRenderer alloc]
                initWithSize:CGSizeMake(out_width, out_height) format:format];
        png = [renderer PNGDataWithActions:^(UIGraphicsImageRendererContext *context) {
            [image drawInRect:CGRectMake(0, 0, out_width, out_height)];
        }];
    }
    if (png == nil)
        *error = @"the image cannot be read";
    return png;
}

static int clipboard_get(UIPasteboard *pasteboard, enum guest_clip_kind kind, const char *file, int stdout_fd,
        int stderr_fd, const char *name) {
    if (kind == GUEST_CLIP_IMAGE) {
        if (!pasteboard.hasImages) {
            dprintf(stderr_fd, "%s: the clipboard holds no image\n", name);
            return 1;
        }
        NSString *error = nil;
        // The slot is held from fetching the pasteboard's bytes to writing
        // the PNG.
        enum guest_image_slot slot = guest_image_slot_take(GUEST_IMAGE_WORK_GUEST, 0);
        if (slot != GUEST_IMAGE_SLOT_TAKEN) {
            dprintf(stderr_fd, "%s: %s\n", name, guest_image_slot_failure(slot));
            return slot == GUEST_IMAGE_SLOT_BUSY ? GUEST_EXIT_BUSY : 1;
        }
        NSData *png = pasteboard_png(pasteboard, &error);
        guest_image_slot_release(GUEST_IMAGE_WORK_GUEST);
        if (png == nil || png.length > CLIPBOARD_IMAGE_BYTES) {
            dprintf(stderr_fd, "%s: %s\n", name, png == nil ? error.UTF8String : "the image is too large");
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

// Guest bytes never go to the clipboard as they are: other apps, and other
// devices through Universal Clipboard, decode what is pasted. The image is
// opened under GuestImage.m's checks and written again, upright and without
// metadata: JPEG for JPEG and HEIC, PNG for the rest.
static int clipboard_set_image(UIPasteboard *pasteboard, const char *file, int stdin_fd, int stderr_fd,
        const char *name) {
    NSString *error = nil;
    NSData *data;
    if (file != NULL) {
        data = guest_read_file(file, GUEST_IMAGE_INPUT_LIMIT, &error);
        if (data == nil) {
            dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
            return GUEST_EXIT_USAGE;
        }
    } else {
        data = stdin_fd >= 0 ? guest_read_fd(stdin_fd, GUEST_IMAGE_INPUT_LIMIT) : nil;
        if (data == nil) {
            dprintf(stderr_fd, "%s: cannot read stdin, or more than 32 MiB\n", name);
            return GUEST_EXIT_USAGE;
        }
    }
    CGImageSourceRef source = guest_image_open_data(data, GUEST_IMAGE_FROM_GUEST, &error);
    if (source == NULL) {
        dprintf(stderr_fd, "%s: %s: %s\n", name, file != NULL ? file : "stdin", error.UTF8String);
        return GUEST_EXIT_USAGE;
    }
    CFStringRef type = CGImageSourceGetType(source);
    bool photo = type != NULL && (CFEqual(type, CFSTR("public.jpeg")) || CFEqual(type, CFSTR("public.heic")) ||
            CFEqual(type, CFSTR("public.heif")));
    struct guest_image_options options = {photo ? GUEST_IMAGE_JPEG : GUEST_IMAGE_PNG, 0, true};
    enum guest_image_format written;
    NSData *clean = guest_image_process(source, &options, &written, &error);
    CFRelease(source);
    if (clean == nil) {
        dprintf(stderr_fd, "%s: %s: %s\n", name, file != NULL ? file : "stdin",
                error.UTF8String ?: "the image cannot be read");
        return 1;
    }
    pasteboard.items = @[@{(written == GUEST_IMAGE_JPEG ? UTTypeJPEG : UTTypePNG).identifier: clean}];
    return 0;
}

int guest_clipboard_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        clipboard_usage(stdout_fd, name);
        dprintf(stdout_fd, "get prints the clipboard's text, or with -t image/png its image as PNG\n"
                "(iOS may ask whether Termios may paste); -o writes FILE instead of stdout.\n"
                "set replaces it with TEXT, or with stdin when no TEXT is given; with -t image/png\n"
                "(any image type) with the image in FILE or stdin, written again as PNG or JPEG.\n"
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
        if (kind == GUEST_CLIP_IMAGE) {
            // Taken before the image is read, so waiting callers hold no
            // image bytes.
            enum guest_image_slot slot = guest_image_slot_take(GUEST_IMAGE_WORK_GUEST, 0);
            if (slot != GUEST_IMAGE_SLOT_TAKEN) {
                dprintf(stderr_fd, "%s: %s\n", name, guest_image_slot_failure(slot));
                return slot == GUEST_IMAGE_SLOT_BUSY ? GUEST_EXIT_BUSY : 1;
            }
            int status = clipboard_set_image(pasteboard, count > 1 ? positional[1] : NULL, stdin_fd, stderr_fd, name);
            guest_image_slot_release(GUEST_IMAGE_WORK_GUEST);
            return status;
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
        UIPasteboard.generalPasteboard.string = text;
    }
    return 0;
}

#endif
