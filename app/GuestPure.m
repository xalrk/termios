// Pure helpers for the guest commands: no UIKit, no kernel state, so they
// can be unit-tested on a Mac (tests/guest-commands/unit.m).

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <Security/SecBase.h>
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#import "GuestPure.h"
#include "GuestPolicyCore.h"

const char *guest_command_name(char **argv) {
    const char *name = strrchr(argv[0], '/');
    return name != NULL ? name + 1 : argv[0];
}

bool guest_wants_help(int argc, char **argv) {
    return argc >= 2 && (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0);
}

NSString *guest_string(const char *argument) {
    NSString *string = [NSString stringWithUTF8String:argument];
    return string != nil ? string : [NSString stringWithCString:argument encoding:NSISOLatin1StringEncoding];
}

int guest_parse_options(int argc, char **argv, const char *spec, guest_option_handler handler, char **positional) {
    int count = 0;
    bool options = true;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (options && strcmp(arg, "--") == 0) {
            options = false;
            continue;
        }
        if (!options || arg[0] != '-' || arg[1] == '\0') {
            positional[count++] = argv[i];
            continue;
        }
        if (arg[2] != '\0')
            return -1;
        const char *letter = strchr(spec, arg[1]);
        if (letter == NULL || arg[1] == ':')
            return -1;
        const char *value = NULL;
        if (letter[1] == ':') {
            if (i + 1 >= argc)
                return -1;
            value = argv[++i];
        }
        if (!handler(arg[1], value))
            return -1;
    }
    return count;
}

int guest_map_long_options(int argc, char **argv, const char *spec, const struct guest_long_option *table,
        char **out) {
    int count = 0;
    if (argc > 0)
        out[count++] = argv[0];
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--") == 0) {
            while (i < argc)
                out[count++] = argv[i++];
            break;
        }
        if (arg[0] == '-' && arg[1] != '-' && arg[1] != '\0' && arg[2] == '\0') {
            const char *letter = strchr(spec, arg[1]);
            out[count++] = argv[i];
            if (letter != NULL && arg[1] != ':' && letter[1] == ':' && i + 1 < argc)
                out[count++] = argv[++i];
            continue;
        }
        const struct guest_long_option *found = NULL;
        const char *value = NULL;
        if (arg[0] == '-' && arg[1] == '-') {
            for (const struct guest_long_option *option = table; option->name != NULL && found == NULL; option++) {
                size_t length = strlen(option->name);
                if (strncmp(arg + 2, option->name, length) != 0)
                    continue;
                if (arg[2 + length] == '\0')
                    found = option;
                else if (arg[2 + length] == '=' && option->value) {
                    found = option;
                    value = arg + 3 + length;
                }
            }
        }
        if (found == NULL) {
            out[count++] = argv[i];
            continue;
        }
        out[count++] = (char *) found->flag;
        if (value != NULL)
            out[count++] = (char *) value;
        else if (found->value && i + 1 < argc)
            out[count++] = argv[++i];
    }
    out[count] = NULL;
    return count;
}

bool guest_parse_timeout(const char *text, double *seconds) {
    return guest_parse_seconds(text, seconds) && *seconds > 0;
}

bool guest_parse_seconds(const char *text, double *seconds) {
    char *end = NULL;
    double value = strtod(text, &end);
    if (end == text || *end != '\0' || !(value >= 0) || value > 86400)
        return false;
    *seconds = value;
    return true;
}

NSString *guest_url_refusal(NSURL *url, bool other_apps) {
    // Shortcuts, the settings, this app and every installer's install link
    // are never opened: the list is the permission core's (GuestPolicyCore.c).
    NSString *scheme = url.scheme.lowercaseString;
    if (url == nil || scheme.length == 0)
        return @"not a URL";
    if ([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"])
        return url.host.length > 0 ? nil : @"no host in the URL";
    if (guest_scheme_hard_denied(scheme.UTF8String))
        return [NSString stringWithFormat:@"%@: URLs are never opened for the guest", scheme];
    return other_apps ? nil : @"only http and https URLs can be opened without -a";
}

NSString *guest_query_value(NSString *value) {
    NSCharacterSet *unreserved = [NSCharacterSet characterSetWithCharactersInString:
            @"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~"];
    return [value stringByAddingPercentEncodingWithAllowedCharacters:unreserved];
}

NSString *guest_clean_text(NSString *text, bool bidi, NSUInteger limit) {
    static NSCharacterSet *controls, *with_bidi;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSMutableCharacterSet *set = [NSMutableCharacterSet characterSetWithRange:NSMakeRange(0x00, 0x20)];
        [set addCharactersInRange:NSMakeRange(0x7f, 0x21)];
        [set removeCharactersInString:@"\n\t"];
        controls = [set copy];
        [set addCharactersInRange:NSMakeRange(0x200e, 2)];
        [set addCharactersInRange:NSMakeRange(0x202a, 5)];
        [set addCharactersInRange:NSMakeRange(0x2066, 4)];
        [set addCharactersInString:@"\u061c"];
        with_bidi = [set copy];
    });
    NSString *clean = [[text componentsSeparatedByCharactersInSet:bidi ? with_bidi : controls]
            componentsJoinedByString:@""];
    if (limit > 0 && clean.length > limit)
        clean = [[clean substringToIndex:[clean rangeOfComposedCharacterSequenceAtIndex:limit].location]
                stringByAppendingString:@"…"];
    return clean;
}

// NaN and infinities have no JSON form: they become null instead of making
// the whole line invalid.
static id json_safe(id value) {
    if ([value isKindOfClass:NSNumber.class]) {
        double number = [value doubleValue];
        return isfinite(number) ? value : [NSNull null];
    }
    if ([value isKindOfClass:NSDictionary.class]) {
        NSMutableDictionary *copy = [NSMutableDictionary dictionaryWithCapacity:[value count]];
        [value enumerateKeysAndObjectsUsingBlock:^(id key, id item, BOOL *stop) {
            copy[key] = json_safe(item);
        }];
        return copy;
    }
    if ([value isKindOfClass:NSArray.class]) {
        NSMutableArray *copy = [NSMutableArray arrayWithCapacity:[value count]];
        for (id item in value)
            [copy addObject:json_safe(item)];
        return copy;
    }
    return value;
}

// Characters a terminal or text viewer may act on, written as \uXXXX
// escapes: DEL and the C1 controls (U+009B starts a control sequence in
// xterm), the line and paragraph separators and the bidirectional controls.
static bool json_escaped(unichar c) {
    return (c >= 0x7f && c <= 0x9f) || c == 0x2028 || c == 0x2029 || c == 0x061c || c == 0x200e || c == 0x200f ||
            (c >= 0x202a && c <= 0x202e) || (c >= 0x2066 && c <= 0x2069);
}

NSString *guest_clean_line(NSString *text, NSUInteger limit) {
    NSMutableCharacterSet *breaks = [NSMutableCharacterSet characterSetWithCharactersInString:@"\n\t\r\u2028\u2029"];
    [breaks addCharactersInRange:NSMakeRange(0x85, 1)];
    NSString *flat = [[text componentsSeparatedByCharactersInSet:breaks] componentsJoinedByString:@" "];
    NSString *clean = guest_clean_text(flat, true, 0);
    NSArray *words = [clean componentsSeparatedByCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
    clean = [[words filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"length > 0"]]
            componentsJoinedByString:@" "];
    return limit > 0 ? guest_clean_text(clean, false, limit) : clean;
}

static NSData *json_line(id object) {
    NSJSONWritingOptions options = NSJSONWritingSortedKeys;
    if (@available(iOS 13.0, macOS 10.15, *))
        options |= NSJSONWritingWithoutEscapingSlashes;
    id safe = json_safe(object);
    NSData *data = [NSJSONSerialization isValidJSONObject:safe] ?
            [NSJSONSerialization dataWithJSONObject:safe options:options error:nil] : nil;
    if (data == nil)
        data = [@"{\"error\":\"output is not valid JSON\"}" dataUsingEncoding:NSUTF8StringEncoding];
    // These characters can only occur inside strings, where an escape is
    // equivalent.
    NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    NSUInteger length = text.length;
    NSMutableString *escaped = nil;
    for (NSUInteger i = 0; i < length; i++) {
        unichar c = [text characterAtIndex:i];
        if (!json_escaped(c)) {
            if (escaped != nil)
                [escaped appendFormat:@"%C", c];
            continue;
        }
        if (escaped == nil)
            escaped = [[text substringToIndex:i] mutableCopy];
        [escaped appendFormat:@"\\u%04x", c];
    }
    NSMutableData *line = escaped != nil ? [[escaped dataUsingEncoding:NSUTF8StringEncoding] mutableCopy] :
            [data mutableCopy];
    [line appendBytes:"\n" length:1];
    return line;
}

NSData *guest_json_line(NSDictionary *object) {
    return json_line(object);
}

NSData *guest_json_array_line(NSArray *array) {
    return json_line(array);
}

// Loopback, private, link-local, unspecified and shared (100.64.0.0/10,
// used by Tailscale and carrier NAT) addresses.
static bool private_ipv4(struct in_addr address) {
    uint32_t a = ntohl(address.s_addr);
    return (a >> 24) == 127 || (a >> 24) == 10 || (a >> 20) == 0xac1 || (a >> 16) == 0xc0a8 ||
            (a >> 16) == 0xa9fe || (a >> 24) == 0 || (a >> 22) == 0x191;
}

bool guest_local_host(NSString *host) {
    NSString *name = host.lowercaseString;
    // No host is treated as local, so it is never classed as public.
    if (name.length == 0)
        return true;
    if ([name hasPrefix:@"["] && [name hasSuffix:@"]"])
        name = [name substringWithRange:NSMakeRange(1, name.length - 2)];
    // "localhost." and "printer.local." name the same hosts as without the dot.
    while ([name hasSuffix:@"."] && name.length > 1)
        name = [name substringToIndex:name.length - 1];
    struct in_addr v4 = {0};
    // inet_aton also reads the short and hexadecimal forms (127.1,
    // 0x7f.0.0.1) that WebKit canonicalises to dotted addresses.
    if ([name rangeOfCharacterFromSet:[[NSCharacterSet characterSetWithCharactersInString:@"0123456789abcdefx."]
            invertedSet]].location == NSNotFound && inet_aton(name.UTF8String, &v4) == 1)
        return private_ipv4(v4);
    struct in6_addr v6;
    if (inet_pton(AF_INET6, name.UTF8String, &v6) == 1) {
        const uint8_t *b = v6.s6_addr;
        if (IN6_IS_ADDR_V4MAPPED(&v6)) {
            struct in_addr mapped;
            memcpy(&mapped, b + 12, 4);
            return private_ipv4(mapped);
        }
        return IN6_IS_ADDR_LOOPBACK(&v6) || IN6_IS_ADDR_UNSPECIFIED(&v6) || (b[0] & 0xfe) == 0xfc ||
                (b[0] == 0xfe && (b[1] & 0xc0) == 0x80);
    }
    return [name isEqualToString:@"localhost"] || [name hasSuffix:@".localhost"] || [name hasSuffix:@".local"] ||
            ![name containsString:@"."];
}

bool guest_parse_viewport(const char *text, int *width, int *height) {
    char *end = NULL;
    long w = strtol(text, &end, 10);
    if (end == text || (*end != 'x' && *end != 'X'))
        return false;
    const char *rest = end + 1;
    long h = strtol(rest, &end, 10);
    if (end == rest || *end != '\0' || w < 100 || h < 100 || w > GUEST_VIEWPORT_MAX || h > GUEST_VIEWPORT_MAX)
        return false;
    *width = (int) w;
    *height = (int) h;
    return true;
}

NSDictionary *guest_key_event(NSString *name) {
    static NSDictionary<NSString *, NSDictionary *> *keys;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        keys = @{
            @"enter": @{@"key": @"Enter", @"code": @"Enter", @"keyCode": @13},
            @"tab": @{@"key": @"Tab", @"code": @"Tab", @"keyCode": @9},
            @"escape": @{@"key": @"Escape", @"code": @"Escape", @"keyCode": @27},
            @"backspace": @{@"key": @"Backspace", @"code": @"Backspace", @"keyCode": @8},
            @"delete": @{@"key": @"Delete", @"code": @"Delete", @"keyCode": @46},
            @"space": @{@"key": @" ", @"code": @"Space", @"keyCode": @32},
            @"arrowup": @{@"key": @"ArrowUp", @"code": @"ArrowUp", @"keyCode": @38},
            @"arrowdown": @{@"key": @"ArrowDown", @"code": @"ArrowDown", @"keyCode": @40},
            @"arrowleft": @{@"key": @"ArrowLeft", @"code": @"ArrowLeft", @"keyCode": @37},
            @"arrowright": @{@"key": @"ArrowRight", @"code": @"ArrowRight", @"keyCode": @39},
            @"home": @{@"key": @"Home", @"code": @"Home", @"keyCode": @36},
            @"end": @{@"key": @"End", @"code": @"End", @"keyCode": @35},
            @"pageup": @{@"key": @"PageUp", @"code": @"PageUp", @"keyCode": @33},
            @"pagedown": @{@"key": @"PageDown", @"code": @"PageDown", @"keyCode": @34},
        };
    });
    NSDictionary *named = keys[name.lowercaseString];
    if (named != nil)
        return named;
    // A single printable character.
    if (name.length == 1 || (name.length == 2 && [name rangeOfComposedCharacterSequenceAtIndex:0].length == 2)) {
        unichar c = [name characterAtIndex:0];
        NSString *code = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ?
                [@"Key" stringByAppendingString:name.uppercaseString] :
                (c >= '0' && c <= '9') ? [@"Digit" stringByAppendingString:name] : @"";
        return @{@"key": name, @"code": code, @"keyCode": @((c >= 'a' && c <= 'z') ? c - 32 : c)};
    }
    return nil;
}

// --- Package inspection for termios install-ipa ---

#define INSTALL_PLIST_LIMIT ((uint32_t) 4 << 20)
#define INSTALL_PLIST_COMPRESSED_LIMIT ((uint32_t) 64 << 10)

static uint16_t read16(const uint8_t *p) { return (uint16_t) (p[0] | p[1] << 8); }
static uint32_t read32(const uint8_t *p) { return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24; }

static bool read_at(int fd, void *buffer, size_t size, off_t offset) {
    return pread(fd, buffer, size, offset) == (ssize_t) size;
}

// Reads the zip's whole central directory and returns the property list of
// its one Payload/NAME.app/Info.plist. An archive an installer could read
// differently is refused: duplicate entry names, more than one app folder,
// names with "..", a leading "/" or a backslash, or an end record whose
// comment does not reach the end of the file. ZIP64 archives are not
// supported.
NSDictionary *guest_package_info(int fd, NSString **folder, NSString **error) {
    struct stat info;
    if (fstat(fd, &info) != 0) {
        *error = @"cannot read the package";
        return nil;
    }
    off_t size = info.st_size;
    size_t tail_size = (size_t) (size < 65557 ? size : 65557);
    uint8_t *tail = malloc(tail_size);
    NSDictionary *plist = nil;
    *error = @"not a zip archive";
    if (tail != NULL && tail_size >= 22 && read_at(fd, tail, tail_size, size - (off_t) tail_size)) {
        for (size_t i = tail_size - 22 + 1; i-- > 0;) {
            if (read32(tail + i) != 0x06054b50)
                continue;
            if (i + 22 + read16(tail + i + 20) != tail_size) {
                *error = @"damaged package (data after the end of the archive)";
                break;
            }
            uint16_t entries = read16(tail + i + 10);
            uint32_t directory_size = read32(tail + i + 12), directory_offset = read32(tail + i + 16);
            if ((off_t) directory_offset + directory_size > size || directory_size > (32u << 20))
                break;
            uint8_t *directory = malloc(directory_size);
            if (directory == NULL || !read_at(fd, directory, directory_size, directory_offset)) {
                free(directory);
                break;
            }
            *error = @"no Payload/NAME.app/Info.plist in the package";
            NSMutableSet<NSString *> *names = [NSMutableSet set], *apps = [NSMutableSet set];
            NSString *problem = nil;
            size_t at = 0;
            for (uint16_t e = 0; e < entries && at + 46 <= directory_size && read32(directory + at) == 0x02014b50; e++) {
                uint16_t method = read16(directory + at + 10);
                uint32_t compressed = read32(directory + at + 20), uncompressed = read32(directory + at + 24);
                uint16_t name_length = read16(directory + at + 28), extra = read16(directory + at + 30),
                        comment = read16(directory + at + 32);
                uint32_t local = read32(directory + at + 42);
                if (at + 46 + name_length > directory_size)
                    break;
                NSString *name = [[NSString alloc] initWithBytes:directory + at + 46 length:name_length
                                                        encoding:NSUTF8StringEncoding];
                at += 46 + (size_t) name_length + extra + comment;
                NSArray<NSString *> *parts = [name componentsSeparatedByString:@"/"];
                if (name == nil || [name hasPrefix:@"/"] || [name containsString:@"\\"] ||
                        [parts containsObject:@".."]) {
                    problem = @"an entry name is not a plain relative path";
                    break;
                }
                if ([names containsObject:name]) {
                    problem = @"the package lists an entry twice";
                    break;
                }
                [names addObject:name];
                if (parts.count >= 2 && [parts[0] isEqualToString:@"Payload"] && [parts[1] hasSuffix:@".app"])
                    [apps addObject:parts[1]];
                if (apps.count > 1) {
                    problem = @"the package contains more than one app";
                    break;
                }
                if (parts.count != 3 || ![parts[0] isEqualToString:@"Payload"] || ![parts[1] hasSuffix:@".app"] ||
                        parts[1].length <= 4 || ![parts[2] isEqualToString:@"Info.plist"])
                    continue;
                if (plist != nil)
                    continue;
                uint8_t header[30];
                if (compressed > INSTALL_PLIST_LIMIT || uncompressed > INSTALL_PLIST_LIMIT ||
                        (method == 8 && compressed > INSTALL_PLIST_COMPRESSED_LIMIT) ||
                        !read_at(fd, header, sizeof(header), local) || read32(header) != 0x04034b50) {
                    problem = @"damaged package, or an Info.plist that is too large";
                    break;
                }
                off_t data_offset = (off_t) local + 30 + read16(header + 26) + read16(header + 28);
                NSMutableData *data = [NSMutableData dataWithLength:compressed];
                if (!read_at(fd, data.mutableBytes, compressed, data_offset)) {
                    problem = @"damaged package";
                    break;
                }
                NSData *content = nil;
                if (method == 0) {
                    content = data;
                } else if (method == 8) {
                    if (@available(iOS 13.0, *))
                        content = [data decompressedDataUsingAlgorithm:NSDataCompressionAlgorithmZlib error:nil];
                }
                if (content.length > INSTALL_PLIST_LIMIT)
                    content = nil;
                id parsed = content != nil ? [NSPropertyListSerialization propertyListWithData:content
                        options:NSPropertyListImmutable format:nil error:nil] : nil;
                if (![parsed isKindOfClass:NSDictionary.class] ||
                        ![parsed[@"CFBundleIdentifier"] isKindOfClass:NSString.class]) {
                    problem = @"the package's Info.plist cannot be read";
                    break;
                }
                plist = parsed;
                *folder = parts[1];
            }
            free(directory);
            if (problem != nil) {
                plist = nil;
                *error = problem;
            } else if (plist != nil) {
                *error = nil;
            }
            break;
        }
    }
    free(tail);
    return plist;
}


// Decides on one request to the install-ipa listener: 200, or the HTTP status
// to refuse it with. Only GET of exactly the route, with exactly the expected
// Host, and none of the headers browsers add to page-initiated requests
// (Origin, Referer, Sec-Fetch-*). The random route is what keeps web pages
// out; the headers are a second line.
int guest_package_request(const char *request, size_t length, const char *host, const char *route) {
    char method[8] = "", target[512] = "";
    char copy[length + 1];
    memcpy(copy, request, length);
    copy[length] = '\0';
    if (sscanf(copy, "%7s %511s", method, target) != 2)
        return 400;
    if (strcmp(method, "GET") != 0)
        return 405;
    NSString *text = [[NSString alloc] initWithBytes:request length:length encoding:NSISOLatin1StringEncoding];
    NSString *given = nil;
    bool browser = false;
    for (NSString *line in [text componentsSeparatedByString:@"\r\n"]) {
        NSRange colon = [line rangeOfString:@":"];
        if (colon.location == NSNotFound)
            continue;
        NSString *field = [line substringToIndex:colon.location].lowercaseString;
        NSString *value = [[line substringFromIndex:colon.location + 1]
                stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        if ([field isEqualToString:@"host"])
            given = value;
        else if ([field isEqualToString:@"origin"] || [field isEqualToString:@"referer"] ||
                [field hasPrefix:@"sec-fetch-"])
            browser = true;
    }
    if (![given isEqualToString:@(host)] || browser)
        return 403;
    return strcmp(target, route) == 0 ? 200 : 404;
}

enum guest_managed_verdict guest_managed_decision(bool exists, bool regular, unsigned long long size,
        const char *head, size_t length) {
    if (!exists)
        return GUEST_MANAGED_CREATE;
    if (!regular || size > GUEST_MANAGED_READ_LIMIT || head == NULL)
        return GUEST_MANAGED_LEAVE;
    static const char marker[] = "Termios-managed", placeholder[] = "# Placeholder for the command";
    // The clipboard commands as earlier versions installed them, before they
    // carried the marker.
    static const char old_clipboard[] = "#!/bin/sh\n# Clipboard commands of other systems, for programs and scripts"
            " that call\n# them, on top of /dev/clipboard";
    if (length >= sizeof(placeholder) - 1 && memcmp(head, placeholder, sizeof(placeholder) - 1) == 0)
        return GUEST_MANAGED_REPLACE;
    if (length >= sizeof(old_clipboard) - 1 && memcmp(head, old_clipboard, sizeof(old_clipboard) - 1) == 0)
        return GUEST_MANAGED_REPLACE;
    size_t limit = length < GUEST_MANAGED_HEAD ? length : GUEST_MANAGED_HEAD;
    for (size_t i = 0; i + sizeof(marker) - 1 <= limit; i++) {
        if (memcmp(head + i, marker, sizeof(marker) - 1) == 0)
            return GUEST_MANAGED_REPLACE;
    }
    return GUEST_MANAGED_LEAVE;
}

// --- termios shortcut ---

bool guest_shortcut_parse(int argc, char **argv, struct guest_shortcut_args *args) {
    __block const char *text = NULL, *file = NULL;
    __block bool clipboard = false;
    __block int inputs = 0;
    __block double seconds = args->seconds;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "i:f:w:p", ^bool(char option, const char *value) {
        switch (option) {
            case 'i': text = value; inputs++; return true;
            case 'f': file = value; inputs++; return true;
            case 'p': clipboard = true; inputs++; return true;
            case 'w': return guest_parse_timeout(value, &seconds);
        }
        return false;
    }, positional);
    if (count != 1 || inputs > 1)
        return false;
    args->name = positional[0];
    args->text = text;
    args->file = file;
    args->clipboard = clipboard;
    args->seconds = seconds;
    return true;
}

NSURL *guest_shortcut_url(NSString *name, NSString *input, bool clipboard, NSString *identifier) {
    NSString *callback = [NSString stringWithFormat:@"termios://x-callback/shortcut/%@/", identifier];
    NSMutableString *query = [NSMutableString stringWithFormat:@"name=%@", guest_query_value(name)];
    if (clipboard)
        [query appendString:@"&input=clipboard"];
    else if (input != nil)
        [query appendFormat:@"&input=text&text=%@", guest_query_value(input)];
    [query appendFormat:@"&x-success=%@&x-cancel=%@&x-error=%@",
            guest_query_value([callback stringByAppendingString:@"success"]),
            guest_query_value([callback stringByAppendingString:@"cancel"]),
            guest_query_value([callback stringByAppendingString:@"error"])];
    return [NSURL URLWithString:[@"shortcuts://x-callback-url/run-shortcut?" stringByAppendingString:query]];
}

NSString *guest_utf8_prefix(NSString *text, NSUInteger limit, bool *cut) {
    NSData *bytes = [text dataUsingEncoding:NSUTF8StringEncoding] ?: [NSData data];
    *cut = bytes.length > limit;
    if (!*cut)
        return text;
    const unsigned char *data = bytes.bytes;
    NSUInteger end = limit;
    // Back to the first byte of the character the limit falls in.
    while (end > 0 && (data[end] & 0xc0) == 0x80)
        end--;
    return [[NSString alloc] initWithBytes:data length:end encoding:NSUTF8StringEncoding] ?: @"";
}

#endif

// --- Inbox copies (app/InboundFiles.m) ---

static bool inbox_name_usable(id name) {
    return [name isKindOfClass:NSString.class] && [name length] > 0 && [name length] <= 1024 &&
            [name rangeOfString:@"/"].location == NSNotFound && ![name isEqualToString:@"."] &&
            ![name isEqualToString:@".."] && [name rangeOfString:@"\0"].location == NSNotFound;
}

static bool inbox_same_item(NSDictionary *record, NSDictionary *identity) {
    if (![identity isKindOfClass:NSDictionary.class])
        return false;
    for (NSString *key in @[@"inode", @"size", @"modified"]) {
        id recorded = record[key], now = identity[key];
        if (![recorded isKindOfClass:NSNumber.class] || ![now isKindOfClass:NSNumber.class] ||
                ![recorded isEqualToNumber:now])
            return false;
    }
    return true;
}

NSDictionary *guest_inbox_record(NSString *name, NSDictionary *identity, NSDate *now) {
    if (!inbox_name_usable(name) || ![identity isKindOfClass:NSDictionary.class])
        return nil;
    NSMutableDictionary *record = [NSMutableDictionary dictionary];
    for (NSString *key in @[@"inode", @"size", @"modified"]) {
        if (![identity[key] isKindOfClass:NSNumber.class])
            return nil;
        record[key] = identity[key];
    }
    record[@"name"] = name;
    record[@"recorded"] = @(now.timeIntervalSince1970);
    return record;
}

NSArray<NSString *> *guest_inbox_expired(NSArray *records, NSDictionary<NSString *, NSDictionary *> *current,
        NSDate *now, NSTimeInterval keep_seconds, NSArray<NSDictionary *> **keep) {
    NSMutableArray<NSString *> *expired = [NSMutableArray array];
    NSMutableArray<NSDictionary *> *kept = [NSMutableArray array];
    NSMutableSet<NSString *> *seen = [NSMutableSet set];
    for (NSDictionary *record in [records isKindOfClass:NSArray.class] ? records : @[]) {
        if (![record isKindOfClass:NSDictionary.class] || !inbox_name_usable(record[@"name"]) ||
                ![record[@"recorded"] isKindOfClass:NSNumber.class])
            continue;
        NSString *name = record[@"name"];
        // One record per name: a later record of the same name is a newer
        // copy, and the older one no longer describes what is there.
        if ([seen containsObject:name])
            [expired removeObject:name];
        [seen addObject:name];
        [kept filterUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(NSDictionary *other, NSDictionary *bindings) {
            return ![other[@"name"] isEqualToString:name];
        }]];
        if (!inbox_same_item(record, current[name]))
            continue;
        double age = now.timeIntervalSince1970 - [record[@"recorded"] doubleValue];
        if (age >= keep_seconds)
            [expired addObject:name];
        else
            [kept addObject:record];
    }
    if (keep != NULL)
        *keep = kept;
    return expired;
}

// --- Image conversion ---

int guest_image_take_options(int argc, char **argv, const char *spec, struct guest_image_options *options,
        NSString **error) {
    *options = (struct guest_image_options) {GUEST_IMAGE_KEEP, 0, false};
    bool jpeg = false, png = false;
    int kept = 1;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "--") == 0) {
            while (i < argc)
                argv[kept++] = argv[i++];
            break;
        }
        const char *value = NULL;
        if (strcmp(arg, "--jpeg") == 0) {
            jpeg = true;
            continue;
        }
        if (strcmp(arg, "--png") == 0) {
            png = true;
            continue;
        }
        if (strcmp(arg, "--strip-location") == 0) {
            options->strip_location = true;
            continue;
        }
        if (strcmp(arg, "--max-edge") == 0) {
            if (i + 1 >= argc) {
                *error = @"--max-edge needs a number of pixels";
                return -1;
            }
            value = argv[++i];
        } else if (strncmp(arg, "--max-edge=", 11) == 0) {
            value = arg + 11;
        }
        if (value != NULL) {
            char *end = NULL;
            long edge = strtol(value, &end, 10);
            if (end == value || *end != '\0' || edge < GUEST_IMAGE_EDGE_MIN || edge > GUEST_IMAGE_EDGE_MAX) {
                *error = [NSString stringWithFormat:@"--max-edge takes %d to %d pixels", GUEST_IMAGE_EDGE_MIN,
                        GUEST_IMAGE_EDGE_MAX];
                return -1;
            }
            options->max_edge = edge;
            continue;
        }
        argv[kept++] = argv[i];
        // A short option's value stays with it.
        if (arg[0] == '-' && arg[1] != '\0' && arg[1] != '-' && arg[2] == '\0' && spec != NULL) {
            const char *letter = strchr(spec, arg[1]);
            if (letter != NULL && letter[1] == ':' && i + 1 < argc)
                argv[kept++] = argv[++i];
        }
    }
    if (jpeg && png) {
        *error = @"--jpeg and --png cannot be combined";
        return -1;
    }
    options->format = jpeg ? GUEST_IMAGE_JPEG : png ? GUEST_IMAGE_PNG : GUEST_IMAGE_KEEP;
    if (kept < argc)
        argv[kept] = NULL;
    return kept;
}

bool guest_image_options_active(const struct guest_image_options *options) {
    return options->format != GUEST_IMAGE_KEEP || options->max_edge > 0 || options->strip_location;
}

void guest_image_scaled_size(double width, double height, long max_edge, double *out_width, double *out_height) {
    double longer = MAX(width, height);
    double scale = max_edge > 0 && longer > max_edge ? (double) max_edge / longer : 1;
    *out_width = MAX(1, round(width * scale));
    *out_height = MAX(1, round(height * scale));
}

enum guest_image_format guest_image_format_for_name(NSString *name) {
    NSString *extension = name.pathExtension.lowercaseString;
    if ([extension isEqualToString:@"jpg"] || [extension isEqualToString:@"jpeg"])
        return GUEST_IMAGE_JPEG;
    if ([extension isEqualToString:@"png"])
        return GUEST_IMAGE_PNG;
    return GUEST_IMAGE_KEEP;
}

NSString *guest_image_output_name(NSString *name, enum guest_image_format format) {
    if (name.length == 0)
        name = @"image";
    if (format == GUEST_IMAGE_KEEP)
        return name;
    NSString *stem = name.pathExtension.length > 0 ? name.stringByDeletingPathExtension : name;
    if (stem.length == 0 || [stem hasSuffix:@"/"])
        stem = @"image";
    return [stem stringByAppendingString:format == GUEST_IMAGE_JPEG ? @".jpg" : @".png"];
}

bool guest_quicklook_as_text(NSString *name) {
    static NSSet<NSString *> *web;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        web = [NSSet setWithArray:@[@"htm", @"html", @"shtm", @"shtml", @"xht", @"xhtm", @"xhtml", @"svg", @"svgz",
                @"webarchive", @"mht", @"mhtml"]];
    });
    return [web containsObject:name.pathExtension.lowercaseString];
}

NSDictionary *guest_image_safe_properties(NSDictionary *properties, bool keep_location) {
    // Camera settings and capture times; nothing that names a person, a
    // place or a device serial number.
    static NSArray<NSString *> *exif_keys, *tiff_keys;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        exif_keys = @[@"DateTimeOriginal", @"DateTimeDigitized", @"OffsetTime", @"OffsetTimeOriginal",
                @"OffsetTimeDigitized", @"SubsecTimeOriginal", @"SubsecTimeDigitized", @"ExposureTime", @"FNumber",
                @"ExposureProgram", @"ISOSpeedRatings", @"ExposureBiasValue", @"MeteringMode", @"Flash",
                @"FocalLength", @"FocalLenIn35mmFilm", @"WhiteBalance", @"LensMake", @"LensModel"];
        tiff_keys = @[@"Make", @"Model", @"DateTime"];
    });
    NSMutableDictionary *safe = [NSMutableDictionary dictionary];
    NSDictionary *exif = [properties[@"{Exif}"] isKindOfClass:NSDictionary.class] ? properties[@"{Exif}"] : nil;
    NSMutableDictionary *exif_out = [NSMutableDictionary dictionary];
    for (NSString *key in exif_keys) {
        if (exif[key] != nil)
            exif_out[key] = exif[key];
    }
    if (exif_out.count > 0)
        safe[@"{Exif}"] = exif_out;
    NSDictionary *tiff = [properties[@"{TIFF}"] isKindOfClass:NSDictionary.class] ? properties[@"{TIFF}"] : nil;
    NSMutableDictionary *tiff_out = [NSMutableDictionary dictionary];
    for (NSString *key in tiff_keys) {
        if (tiff[key] != nil)
            tiff_out[key] = tiff[key];
    }
    tiff_out[@"Orientation"] = @1;
    safe[@"{TIFF}"] = tiff_out;
    safe[@"Orientation"] = @1;
    if (keep_location && [properties[@"{GPS}"] isKindOfClass:NSDictionary.class])
        safe[@"{GPS}"] = properties[@"{GPS}"];
    return safe;
}

// --- termios clipboard: types ---

enum guest_clip_kind guest_clipboard_kind(const char *type, bool writing) {
    if (type == NULL)
        return GUEST_CLIP_UNKNOWN;
    static const char *const text[] = {"text", "text/plain", "UTF8_STRING", "STRING", "TEXT", NULL};
    for (const char *const *name = text; *name != NULL; name++) {
        if (strcmp(type, *name) == 0)
            return GUEST_CLIP_TEXT;
    }
    // text/plain;charset=utf-8, in any case and spacing.
    if (strncasecmp(type, "text/plain;", 11) == 0) {
        const char *p = type + 11;
        while (*p == ' ')
            p++;
        if (strcasecmp(p, "charset=utf-8") == 0 || strcasecmp(p, "charset=utf8") == 0)
            return GUEST_CLIP_TEXT;
        return GUEST_CLIP_UNKNOWN;
    }
    if (strcmp(type, "image") == 0 || strcmp(type, "image/png") == 0)
        return GUEST_CLIP_IMAGE;
    if (writing && strncmp(type, "image/", 6) == 0 && type[6] != '\0')
        return GUEST_CLIP_IMAGE;
    return GUEST_CLIP_UNKNOWN;
}

NSArray<NSString *> *guest_clipboard_types(bool has_text, bool has_image) {
    NSMutableArray *types = [NSMutableArray array];
    if (has_text)
        [types addObjectsFromArray:@[@"text/plain;charset=utf-8", @"text/plain"]];
    if (has_image)
        [types addObject:@"image/png"];
    return types;
}

NSString *guest_image_magic(const unsigned char *b, size_t n) {
    if (n >= 8 && memcmp(b, "\x89PNG\r\n\x1a\n", 8) == 0)
        return @"image/png";
    if (n >= 3 && b[0] == 0xff && b[1] == 0xd8 && b[2] == 0xff)
        return @"image/jpeg";
    if (n >= 6 && (memcmp(b, "GIF87a", 6) == 0 || memcmp(b, "GIF89a", 6) == 0))
        return @"image/gif";
    if (n >= 4 && (memcmp(b, "II*\0", 4) == 0 || memcmp(b, "MM\0*", 4) == 0))
        return @"image/tiff";
    if (n >= 2 && b[0] == 'B' && b[1] == 'M')
        return @"image/bmp";
    if (n >= 12 && memcmp(b, "RIFF", 4) == 0 && memcmp(b + 8, "WEBP", 4) == 0)
        return @"image/webp";
    if (n >= 12 && memcmp(b + 4, "ftyp", 4) == 0) {
        if (memcmp(b + 8, "avif", 4) == 0 || memcmp(b + 8, "avis", 4) == 0)
            return @"image/avif";
        static const char *const brands[] = {"heic", "heix", "hevc", "heim", "heis", "mif1", "msf1", NULL};
        for (const char *const *brand = brands; *brand != NULL; brand++) {
            if (memcmp(b + 8, *brand, 4) == 0)
                return @"image/heic";
        }
    }
    return nil;
}

// --- termios diff ---

NSString *guest_utf8_lossy(NSData *data) {
    NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    if (text != nil)
        return text;
    const unsigned char *b = data.bytes;
    size_t n = data.length;
    NSMutableData *clean = [NSMutableData dataWithCapacity:n + 16];
    static const unsigned char replacement[] = {0xef, 0xbf, 0xbd};
    size_t i = 0;
    while (i < n) {
        unsigned char c = b[i];
        if (c < 0x80) {
            [clean appendBytes:b + i length:1];
            i++;
            continue;
        }
        size_t length = (c >= 0xc2 && c <= 0xdf) ? 2 : (c >= 0xe0 && c <= 0xef) ? 3 : (c >= 0xf0 && c <= 0xf4) ? 4 : 0;
        // The longest valid start of a sequence (a "maximal subpart", as
        // the WHATWG decoder counts them) becomes one U+FFFD.
        size_t k = 1;
        while (length > 0 && k < length && i + k < n) {
            unsigned char lower = 0x80, upper = 0xbf;
            if (k == 1) {
                if (c == 0xe0)
                    lower = 0xa0;
                else if (c == 0xed)
                    upper = 0x9f;
                else if (c == 0xf0)
                    lower = 0x90;
                else if (c == 0xf4)
                    upper = 0x8f;
            }
            if (b[i + k] < lower || b[i + k] > upper)
                break;
            k++;
        }
        if (length > 0 && k == length) {
            [clean appendBytes:b + i length:length];
        } else {
            [clean appendBytes:replacement length:sizeof(replacement)];
            if (length == 0)
                k = 1;
        }
        i += k;
    }
    return [[NSString alloc] initWithData:clean encoding:NSUTF8StringEncoding] ?: @"";
}

// Appends JSON's UTF-8 with '<', '>', '&', U+2028 and U+2029 as \u escapes,
// in one pass. Each appears in JSON only inside strings, where an escape
// means the same character.
static void append_json_for_html(NSMutableData *out, NSData *json) {
    const unsigned char *b = json.bytes;
    size_t n = json.length, start = 0;
    for (size_t i = 0; i < n; i++) {
        const char *escape = NULL;
        size_t skip = 1;
        if (b[i] == '<')
            escape = "\\u003c";
        else if (b[i] == '>')
            escape = "\\u003e";
        else if (b[i] == '&')
            escape = "\\u0026";
        else if (b[i] == 0xe2 && i + 2 < n && b[i + 1] == 0x80 && (b[i + 2] == 0xa8 || b[i + 2] == 0xa9)) {
            escape = b[i + 2] == 0xa8 ? "\\u2028" : "\\u2029";
            skip = 3;
        }
        if (escape == NULL)
            continue;
        [out appendBytes:b + start length:i - start];
        [out appendBytes:escape length:6];
        i += skip - 1;
        start = i + 1;
    }
    [out appendBytes:b + start length:n - start];
}

NSData *guest_json_for_html(id object) {
    if (![NSJSONSerialization isValidJSONObject:object])
        return nil;
    NSData *json = [NSJSONSerialization dataWithJSONObject:object options:NSJSONWritingSortedKeys error:nil];
    if (json == nil)
        return nil;
    NSMutableData *out = [NSMutableData dataWithCapacity:json.length + json.length / 8];
    append_json_for_html(out, json);
    return out;
}

static void append_text(NSMutableData *out, NSString *text) {
    NSData *bytes = [text dataUsingEncoding:NSUTF8StringEncoding];
    [out appendData:bytes];
}

NSData *guest_diff_page(NSString *script, NSString *diff, bool truncated, NSDictionary *theme, NSString *nonce) {
    NSCharacterSet *base64 = [NSCharacterSet characterSetWithCharactersInString:
            @"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/="];
    if (script == nil || nonce.length < 16 || [nonce rangeOfCharacterFromSet:base64.invertedSet].location != NSNotFound ||
            [script rangeOfString:@"</script" options:NSCaseInsensitiveSearch].location != NSNotFound ||
            [script rangeOfString:@"<!--"].location != NSNotFound)
        return nil;
    NSMutableData *page = nil;
    @autoreleasepool {
        NSData *json = [NSJSONSerialization isValidJSONObject:@{@"theme": theme ?: @{}}] ?
                [NSJSONSerialization dataWithJSONObject:@{@"diff": diff ?: @"", @"truncated": @(truncated),
                        @"theme": theme ?: @{}} options:NSJSONWritingSortedKeys error:nil] : nil;
        if (json == nil)
            return nil;
        page = [NSMutableData dataWithCapacity:json.length + json.length / 8 + script.length + 1024];
        append_text(page, [NSString stringWithFormat:@"<!DOCTYPE html>\n<html lang=\"en\"><head><meta charset=\"utf-8\">\n"
                "<meta http-equiv=\"Content-Security-Policy\" content=\"default-src 'none'; script-src 'nonce-%@'; "
                "style-src 'nonce-%@'; img-src 'none'; base-uri 'none'; form-action 'none'\">\n"
                "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1, viewport-fit=cover\">\n"
                "<title>Diff</title>\n</head><body>\n"
                "<script type=\"application/json\" id=\"termios-diff-data\">", nonce, nonce]);
        append_json_for_html(page, json);
        append_text(page, [NSString stringWithFormat:@"</script>\n<script nonce=\"%@\">", nonce]);
        append_text(page, script);
        append_text(page, @"\nTermiosDiff.start(document);</script>\n</body></html>\n");
    }
    return page;
}

// --- Reading a stream with a stall limit ---

NSMutableData *guest_read_stream(int fd, size_t limit, int stall_seconds, bool (^cancelled)(void), enum guest_read_end *end) {
    NSMutableData *data = [NSMutableData data];
    char buffer[65536];
    int idle = 0;
    *end = GUEST_READ_EOF;
    for (;;) {
        struct pollfd ready = {fd, POLLIN, 0};
        int polled = poll(&ready, 1, 1000);
        if (polled < 0 && errno != EINTR)
            break;
        if (cancelled != NULL && cancelled()) {
            *end = GUEST_READ_CANCELLED;
            break;
        }
        if (polled <= 0) {
            if (++idle >= stall_seconds) {
                *end = GUEST_READ_STALLED;
                break;
            }
            continue;
        }
        idle = 0;
        ssize_t n = read(fd, buffer, sizeof(buffer));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        size_t room = limit - data.length;
        [data appendBytes:buffer length:MIN((size_t) n, room)];
        if ((size_t) n > room) {
            *end = GUEST_READ_TRUNCATED;
            break;
        }
    }
    return data;
}

// --- termios ble ---

static int hex_digit(char c);

// The Bluetooth Base UUID after its first 4 bytes.
static const uint8_t ble_base_tail[12] = {0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb};

static bool ble_hex_bytes(const char *text, size_t count, uint8_t *out) {
    for (size_t i = 0; i < count; i++) {
        int high = hex_digit(text[2 * i]), low = high < 0 ? -1 : hex_digit(text[2 * i + 1]);
        if (low < 0)
            return false;
        out[i] = (uint8_t) (high << 4 | low);
    }
    return true;
}

bool guest_ble_parse_identifier(const char *text, uint8_t out[16]) {
    // 8-4-4-4-12 hex digits.
    static const size_t groups[] = {4, 2, 2, 2, 6};
    if (text == NULL || strlen(text) != 36)
        return false;
    size_t at = 0, written = 0;
    for (size_t g = 0; g < sizeof(groups) / sizeof(groups[0]); g++) {
        if (g > 0 && text[at++] != '-')
            return false;
        if (!ble_hex_bytes(text + at, groups[g], out + written))
            return false;
        at += 2 * groups[g];
        written += groups[g];
    }
    return written == 16 && text[at] == '\0';
}

size_t guest_ble_canonical_uuid(const uint8_t *bytes, size_t length, uint8_t out[16]) {
    uint8_t full[16];
    if (length == 2 || length == 4) {
        memset(full, 0, 4);
        memcpy(full + 4 - length, bytes, length);
        memcpy(full + 4, ble_base_tail, sizeof(ble_base_tail));
    } else if (length == 16) {
        memcpy(full, bytes, 16);
    } else {
        return 0;
    }
    if (full[0] == 0 && full[1] == 0 && memcmp(full + 4, ble_base_tail, sizeof(ble_base_tail)) == 0) {
        out[0] = full[2];
        out[1] = full[3];
        return 2;
    }
    memcpy(out, full, 16);
    return 16;
}

size_t guest_ble_parse_uuid(const char *text, uint8_t out[16]) {
    uint8_t bytes[16];
    if (text != NULL && strlen(text) == 4)
        return ble_hex_bytes(text, 2, bytes) ? guest_ble_canonical_uuid(bytes, 2, out) : 0;
    return guest_ble_parse_identifier(text, bytes) ? guest_ble_canonical_uuid(bytes, 16, out) : 0;
}

NSString *guest_ble_uuid_text(const uint8_t *uuid, size_t length) {
    if (length == 2)
        return [NSString stringWithFormat:@"%02X%02X", uuid[0], uuid[1]];
    if (length != 16)
        return nil;
    NSMutableString *text = [NSMutableString stringWithCapacity:36];
    for (size_t i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10)
            [text appendString:@"-"];
        [text appendFormat:@"%02X", uuid[i]];
    }
    return text;
}

NSString *guest_ble_hex(NSData *data) {
    // From a table: this runs on the Bluetooth queue for every notification.
    static const char digits[] = "0123456789abcdef";
    const uint8_t *bytes = data.bytes;
    NSUInteger length = data.length;
    NSMutableData *text = [NSMutableData dataWithLength:length * 2];
    char *out = text.mutableBytes;
    for (NSUInteger i = 0; i < length; i++) {
        out[2 * i] = digits[bytes[i] >> 4];
        out[2 * i + 1] = digits[bytes[i] & 0xf];
    }
    return [[NSString alloc] initWithData:text encoding:NSASCIIStringEncoding] ?: @"";
}

NSString *guest_ble_name(NSString *name) {
    if (![name isKindOfClass:NSString.class])
        return nil;
    NSString *clean = guest_clean_line(name, GUEST_BLE_NAME_MAX);
    return clean.length > 0 ? clean : nil;
}

bool guest_ble_name_matches(NSString *advertised, const char *text) {
    if (![advertised isKindOfClass:NSString.class] || text == NULL)
        return false;
    // nil for a string that is not valid Unicode (a lone surrogate).
    NSData *bytes = [advertised dataUsingEncoding:NSUTF8StringEncoding];
    size_t length = strlen(text);
    return bytes != nil && bytes.length == length && memcmp(bytes.bytes, text, length) == 0;
}

NSString *guest_ble_device_detail(const char *text, bool by_name) {
    // Quoted, so a name cannot read as part of the sentence around it.
    NSString *clean = guest_clean_line(guest_string(text != NULL ? text : ""), GUEST_BLE_DETAIL_MAX);
    return by_name ? [NSString stringWithFormat:@"the device named \"%@\"", clean] :
            [NSString stringWithFormat:@"device %@", clean];
}

NSArray<NSString *> *guest_ble_properties(unsigned long properties) {
    static NSString *const names[] = {
        @"broadcast", @"read", @"write-without-response", @"write", @"notify", @"indicate", @"signed-write",
        @"extended",
    };
    NSMutableArray *found = [NSMutableArray array];
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (properties & (1ul << i))
            [found addObject:names[i]];
    }
    return found;
}

NSArray<NSData *> *guest_ble_split(NSData *data, NSUInteger maximum) {
    if (maximum == 0)
        maximum = 20;
    if (maximum > GUEST_BLE_WRITE_MAX)
        maximum = GUEST_BLE_WRITE_MAX;
    NSMutableArray *pieces = [NSMutableArray array];
    for (NSUInteger at = 0; at < data.length; at += maximum)
        [pieces addObject:[data subdataWithRange:NSMakeRange(at, MIN(maximum, data.length - at))]];
    return pieces;
}

NSDictionary *guest_ble_device(NSString *identifier, NSString *name, long rssi, NSArray<NSString *> *services,
        int connectable) {
    NSArray *listed = services ?: @[];
    if (listed.count > GUEST_BLE_ADVERTISED_MAX)
        listed = [listed subarrayWithRange:NSMakeRange(0, GUEST_BLE_ADVERTISED_MAX)];
    NSString *clean = guest_ble_name(name);
    return @{@"identifier": identifier ?: @"", @"name": clean ?: [NSNull null],
            @"rssi": rssi == 127 ? [NSNull null] : @(rssi), @"services": listed,
            @"connectable": connectable < 0 ? [NSNull null] : connectable != 0 ? @YES : @NO};
}

NSData *guest_ble_scan_output(NSArray<NSDictionary *> *devices, bool json) {
    NSArray *sorted = [devices sortedArrayUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) {
        id x = a[@"rssi"], y = b[@"rssi"];
        bool has_x = [x isKindOfClass:NSNumber.class], has_y = [y isKindOfClass:NSNumber.class];
        if (has_x != has_y)
            return has_x ? NSOrderedAscending : NSOrderedDescending;
        if (has_x && [x longValue] != [y longValue])
            return [x longValue] > [y longValue] ? NSOrderedAscending : NSOrderedDescending;
        return [(NSString *) a[@"identifier"] compare:(NSString *) b[@"identifier"]];
    }];
    if (json)
        return guest_json_array_line(sorted);
    NSMutableString *text = [NSMutableString string];
    for (NSDictionary *device in sorted) {
        id rssi = device[@"rssi"], name = device[@"name"], connectable = device[@"connectable"];
        NSArray *services = device[@"services"];
        [text appendFormat:@"%@\t%@\t%@\t%@\t%@\n", device[@"identifier"],
                [rssi isKindOfClass:NSNumber.class] ? [(NSNumber *) rssi stringValue] : @"-",
                ![connectable isKindOfClass:NSNumber.class] ? @"-" :
                        [connectable boolValue] ? @"connectable" : @"not-connectable",
                [name isKindOfClass:NSString.class] ? name : @"-",
                services.count > 0 ? [services componentsJoinedByString:@","] : @"-"];
    }
    return [text dataUsingEncoding:NSUTF8StringEncoding];
}

NSData *guest_ble_info_text(NSDictionary *device) {
    id name = device[@"name"];
    NSMutableString *text = [NSMutableString stringWithFormat:@"device %@%@\n", device[@"identifier"],
            [name isKindOfClass:NSString.class] ? [@" " stringByAppendingString:name] : @""];
    for (NSDictionary *service in device[@"services"]) {
        [text appendFormat:@"service %@\n", service[@"uuid"]];
        for (NSDictionary *characteristic in service[@"characteristics"]) {
            NSArray *properties = characteristic[@"properties"];
            [text appendFormat:@"  characteristic %@ %@\n", characteristic[@"uuid"],
                    properties.count > 0 ? [properties componentsJoinedByString:@","] : @"-"];
        }
    }
    return [text dataUsingEncoding:NSUTF8StringEncoding];
}

// --- Output for a reader that may stop reading ---

@implementation GuestPendingOutput {
    NSMutableArray<NSData *> *_pieces;
    size_t _begun; // bytes of _pieces[0] already written
    NSUInteger _limit;
    unsigned long _dropped;
    bool _failed;
}

- (instancetype)initWithLimit:(NSUInteger)limit {
    if ((self = [super init])) {
        _pieces = [NSMutableArray array];
        _limit = limit < 2 ? 2 : limit;
    }
    return self;
}

- (NSUInteger)add:(NSData *)data {
    if (data.length == 0)
        return 0;
    @synchronized (self) {
        if (_failed)
            return 0;
        NSUInteger dropped = 0;
        if (_pieces.count >= _limit) {
            // The piece begun stays; with a limit of 2 or more there is
            // always another to drop.
            [_pieces removeObjectAtIndex:_begun > 0 ? 1 : 0];
            _dropped++;
            dropped = 1;
        }
        [_pieces addObject:[data copy]];
        return dropped;
    }
}

- (void)failLocked {
    _failed = true;
    [_pieces removeAllObjects];
    _begun = 0;
}

- (bool)flushNow:(int)fd {
    @synchronized (self) {
        while (!_failed && _pieces.count > 0) {
            struct pollfd ready = {.fd = fd, .events = POLLOUT};
            int polled = poll(&ready, 1, 0);
            if (polled < 0 && errno == EINTR)
                break;
            if (polled < 0 || (polled > 0 && (ready.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)) {
                [self failLocked];
                break;
            }
            if (polled == 0 || (ready.revents & POLLOUT) == 0)
                break;
            // A pipe that polls writable takes PIPE_BUF bytes (at least 512)
            // at once, so this write does not wait.
            NSData *piece = _pieces[0];
            size_t length = MIN(piece.length - _begun, (size_t) GUEST_PENDING_CHUNK);
            ssize_t written = write(fd, (const char *) piece.bytes + _begun, length);
            if (written < 0 && (errno == EINTR || errno == EAGAIN))
                break;
            if (written <= 0) {
                [self failLocked];
                break;
            }
            _begun += (size_t) written;
            if (_begun >= piece.length) {
                [_pieces removeObjectAtIndex:0];
                _begun = 0;
            }
        }
        return !_failed;
    }
}

- (bool)flushAll:(int)fd cancelled:(bool (^)(void))cancelled {
    NSMutableData *rest = [NSMutableData data];
    @synchronized (self) {
        if (_failed)
            return false;
        for (NSUInteger i = 0; i < _pieces.count; i++) {
            NSData *piece = _pieces[i];
            size_t skip = i == 0 ? _begun : 0;
            [rest appendBytes:(const char *) piece.bytes + skip length:piece.length - skip];
        }
        [_pieces removeAllObjects];
        _begun = 0;
    }
    // Written outside the lock, so other threads can still add meanwhile.
    if (!guest_write_cancellable(fd, rest.bytes, rest.length, cancelled)) {
        @synchronized (self) {
            [self failLocked];
        }
        return false;
    }
    return true;
}

- (NSUInteger)count {
    @synchronized (self) {
        return _pieces.count;
    }
}

- (unsigned long)dropped {
    @synchronized (self) {
        return _dropped;
    }
}

@end

bool guest_write_cancellable(int fd, const void *bytes, size_t length, bool (^cancelled)(void)) {
    const char *next = bytes;
    while (length > 0) {
        // A guest signal only marks the command cancelled; it never
        // interrupts a host write, so the wait for room is cut into slices.
        if (cancelled != nil && cancelled())
            return false;
        struct pollfd ready = {.fd = fd, .events = POLLOUT};
        int polled = poll(&ready, 1, GUEST_WRITE_SLICE_MS);
        if (polled < 0 && errno == EINTR)
            continue;
        if (polled < 0 || (polled > 0 && (ready.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0))
            return false;
        if (polled == 0 || (ready.revents & POLLOUT) == 0)
            continue;
        ssize_t written = write(fd, next, MIN(length, (size_t) GUEST_PENDING_CHUNK));
        if (written < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (written <= 0)
            return false;
        next += written;
        length -= (size_t) written;
    }
    return true;
}

bool (^guest_reply_cancelled(int fd, bool (^cancelled)(void)))(void) {
    if (cancelled == nil)
        return nil;
    return ^bool {
        if (!cancelled())
            return false;
        // Cancelled: go on only while the reader takes more now.
        struct pollfd ready = {.fd = fd, .events = POLLOUT};
        return !(poll(&ready, 1, 0) == 1 && (ready.revents & POLLOUT) != 0 &&
                (ready.revents & (POLLERR | POLLHUP | POLLNVAL)) == 0);
    };
}

bool guest_write_reply(int fd, const void *bytes, size_t length, bool (^cancelled)(void)) {
    return guest_write_cancellable(fd, bytes, length, guest_reply_cancelled(fd, cancelled));
}

// --- The image slots ---

bool guest_image_queue_join(struct guest_image_queue *queue, int limit, unsigned long *ticket) {
    if (limit > GUEST_IMAGE_QUEUE_MAX)
        limit = GUEST_IMAGE_QUEUE_MAX;
    if (queue->count >= limit)
        return false;
    *ticket = ++queue->next;
    queue->waiting[queue->count++] = *ticket;
    return true;
}

bool guest_image_queue_take(struct guest_image_queue *queue, unsigned long ticket) {
    if (queue->held || queue->count == 0 || queue->waiting[0] != ticket)
        return false;
    guest_image_queue_leave(queue, ticket);
    queue->held = true;
    return true;
}

void guest_image_queue_leave(struct guest_image_queue *queue, unsigned long ticket) {
    int kept = 0;
    for (int i = 0; i < queue->count; i++) {
        if (queue->waiting[i] != ticket)
            queue->waiting[kept++] = queue->waiting[i];
    }
    queue->count = kept;
}

void guest_image_queue_release(struct guest_image_queue *queue) {
    queue->held = false;
}

// --- termios secret set ---

int32_t guest_secret_store(int32_t (^add)(void), int32_t (^update)(void)) {
    int32_t status = add();
    if (status == errSecDuplicateItem)
        status = update();
    return status;
}

int guest_secret_exit_status(int32_t status) {
    switch (status) {
        case errSecSuccess:
            return 0;
        case errSecInteractionNotAllowed:
        case errSecNotAvailable:
            return GUEST_SECRET_EXIT_UNAVAILABLE;
    }
    return 1;
}

// --- termios dialog: date, time and counter values ---

static bool digits(const char *text, size_t count, int *value) {
    int result = 0;
    for (size_t i = 0; i < count; i++) {
        if (text[i] < '0' || text[i] > '9')
            return false;
        result = result * 10 + (text[i] - '0');
    }
    *value = result;
    return true;
}

bool guest_dialog_parse_date(const char *text, int *year, int *month, int *day) {
    static const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int y, m, d;
    if (text == NULL || strlen(text) != 10 || text[4] != '-' || text[7] != '-' || !digits(text, 4, &y) ||
            !digits(text + 5, 2, &m) || !digits(text + 8, 2, &d) || y < 1 || m < 1 || m > 12 || d < 1)
        return false;
    bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    if (d > days[m - 1] + (m == 2 && leap ? 1 : 0))
        return false;
    *year = y;
    *month = m;
    *day = d;
    return true;
}

bool guest_dialog_parse_time(const char *text, int *hour, int *minute) {
    int h, m;
    if (text == NULL || strlen(text) != 5 || text[2] != ':' || !digits(text, 2, &h) || !digits(text + 3, 2, &m) ||
            h > 23 || m > 59)
        return false;
    *hour = h;
    *minute = m;
    return true;
}

bool guest_dialog_parse_integer(const char *text, long *value) {
    if (text == NULL || *text == '\0' || isspace((unsigned char) *text))
        return false;
    char *end = NULL;
    errno = 0;
    long result = strtol(text, &end, 10);
    if (errno != 0 || *end != '\0' || result < -GUEST_DIALOG_COUNTER_LIMIT || result > GUEST_DIALOG_COUNTER_LIMIT)
        return false;
    *value = result;
    return true;
}

bool guest_dialog_parse_range(const char *text, long *minimum, long *maximum) {
    const char *comma = text != NULL ? strchr(text, ',') : NULL;
    if (comma == NULL || strchr(comma + 1, ',') != NULL || comma - text >= 32)
        return false;
    char first[32];
    snprintf(first, sizeof(first), "%.*s", (int) (comma - text), text);
    long a, b;
    if (!guest_dialog_parse_integer(first, &a) || !guest_dialog_parse_integer(comma + 1, &b))
        return false;
    *minimum = a < b ? a : b;
    *maximum = a < b ? b : a;
    return true;
}

// --- termios midi: MIDI 1.0 byte streams ---

int guest_midi_message_length(uint8_t status) {
    if (status < 0x80)
        return -1;
    if (status < 0xf0) {
        uint8_t kind = status & 0xf0;
        return kind == 0xc0 || kind == 0xd0 ? 2 : 3;
    }
    switch (status) {
        case 0xf0: return 0;
        case 0xf1: case 0xf3: return 2;
        case 0xf2: return 3;
        case 0xf6: case 0xf8: case 0xfa: case 0xfb: case 0xfc: case 0xfe: case 0xff: return 1;
        default: return -1; // f4, f5, f7, f9, fd
    }
}

bool guest_midi_validate(const uint8_t *bytes, size_t length, const char **error) {
    if (length == 0) {
        *error = "no bytes to send";
        return false;
    }
    size_t i = 0;
    while (i < length) {
        int need = guest_midi_message_length(bytes[i]);
        if (need < 0) {
            *error = bytes[i] < 0x80 ? "a data byte where a status byte must start a message" :
                    "a status byte that starts no message";
            return false;
        }
        if (need == 0) {
            size_t end = i + 1;
            while (end < length && bytes[end] < 0x80)
                end++;
            if (end >= length || bytes[end] != 0xf7) {
                *error = "a System Exclusive message that does not end with f7";
                return false;
            }
            i = end + 1;
            continue;
        }
        if (i + (size_t) need > length) {
            *error = "a message without all of its data bytes";
            return false;
        }
        for (int k = 1; k < need; k++) {
            if (bytes[i + (size_t) k] >= 0x80) {
                *error = "a message without all of its data bytes";
                return false;
            }
        }
        i += (size_t) need;
    }
    return true;
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

int guest_midi_parse_hex(int count, char **arguments, uint8_t *out, size_t capacity) {
    size_t written = 0;
    for (int a = 0; a < count; a++) {
        const char *p = arguments[a];
        while (*p != '\0') {
            if (*p == ' ' || *p == ',' || *p == '\t') {
                p++;
                continue;
            }
            if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X'))
                p += 2;
            bool any = false;
            while (hex_digit(*p) >= 0) {
                int high = hex_digit(p[0]), low = hex_digit(p[1]);
                if (low < 0 || written >= capacity)
                    return -1;
                out[written++] = (uint8_t) (high << 4 | low);
                p += 2;
                any = true;
            }
            if (!any || (*p != '\0' && *p != ' ' && *p != ',' && *p != '\t'))
                return -1;
        }
    }
    return (int) written;
}

void guest_midi_read(struct guest_midi_reader *reader, const uint8_t *bytes, size_t length,
        void (^emit)(const uint8_t *message, size_t length, bool partial)) {
    for (size_t i = 0; i < length; i++) {
        uint8_t byte = bytes[i];
        if (byte >= 0xf8) {
            if (guest_midi_message_length(byte) == 1)
                emit(&byte, 1, false);
            continue;
        }
        if (reader->sysex) {
            if (byte < 0x80) {
                if (reader->have == sizeof(reader->message)) {
                    emit(reader->message, reader->have, true);
                    reader->have = 0;
                }
                reader->message[reader->have++] = byte;
                continue;
            }
            // F7, or any other status byte, ends it.
            if (byte == 0xf7) {
                if (reader->have == sizeof(reader->message)) {
                    emit(reader->message, reader->have, true);
                    reader->have = 0;
                }
                reader->message[reader->have++] = byte;
            }
            emit(reader->message, reader->have, false);
            reader->sysex = false;
            reader->have = reader->need = 0;
            if (byte == 0xf7)
                continue;
        }
        if (byte >= 0x80) {
            int need = guest_midi_message_length(byte);
            reader->have = reader->need = 0;
            // System common messages cancel running status.
            reader->running = byte < 0xf0 ? byte : 0;
            if (need < 0)
                continue;
            reader->message[0] = byte;
            reader->have = 1;
            if (need == 0) {
                reader->sysex = true;
                continue;
            }
            reader->need = (size_t) need;
        } else {
            if (reader->have == 0) {
                if (reader->running == 0)
                    continue; // a stray data byte
                reader->message[0] = reader->running;
                reader->have = 1;
                reader->need = (size_t) guest_midi_message_length(reader->running);
            }
            reader->message[reader->have++] = byte;
        }
        if (reader->need > 0 && reader->have == reader->need) {
            emit(reader->message, reader->have, false);
            reader->have = reader->need = 0;
        }
    }
}

NSDictionary *guest_midi_describe(const uint8_t *message, size_t length) {
    NSMutableString *hex = [NSMutableString string];
    for (size_t i = 0; i < length; i++)
        [hex appendFormat:i == 0 ? @"%02x" : @" %02x", message[i]];
    NSMutableDictionary *fields = [NSMutableDictionary dictionaryWithObject:hex forKey:@"bytes"];
    uint8_t status = length > 0 ? message[0] : 0;
    int a = length > 1 ? message[1] : 0, b = length > 2 ? message[2] : 0;
    if (status >= 0x80 && status < 0xf0) {
        fields[@"channel"] = @((status & 0x0f) + 1);
        switch (status & 0xf0) {
            case 0x80: fields[@"type"] = @"note-off"; fields[@"note"] = @(a); fields[@"velocity"] = @(b); break;
            case 0x90: fields[@"type"] = @"note-on"; fields[@"note"] = @(a); fields[@"velocity"] = @(b); break;
            case 0xa0: fields[@"type"] = @"poly-pressure"; fields[@"note"] = @(a); fields[@"pressure"] = @(b); break;
            case 0xb0: fields[@"type"] = @"control-change"; fields[@"controller"] = @(a); fields[@"value"] = @(b); break;
            case 0xc0: fields[@"type"] = @"program-change"; fields[@"program"] = @(a); break;
            case 0xd0: fields[@"type"] = @"channel-pressure"; fields[@"pressure"] = @(a); break;
            default: fields[@"type"] = @"pitch-bend"; fields[@"value"] = @((a | b << 7) - 8192); break;
        }
        return fields;
    }
    switch (status) {
        case 0xf0: fields[@"type"] = @"sysex"; fields[@"length"] = @(length); break;
        case 0xf1: fields[@"type"] = @"time-code"; fields[@"value"] = @(a); break;
        case 0xf2: fields[@"type"] = @"song-position"; fields[@"value"] = @(a | b << 7); break;
        case 0xf3: fields[@"type"] = @"song-select"; fields[@"song"] = @(a); break;
        case 0xf6: fields[@"type"] = @"tune-request"; break;
        case 0xf8: fields[@"type"] = @"clock"; break;
        case 0xfa: fields[@"type"] = @"start"; break;
        case 0xfb: fields[@"type"] = @"continue"; break;
        case 0xfc: fields[@"type"] = @"stop"; break;
        case 0xfe: fields[@"type"] = @"active-sensing"; break;
        case 0xff: fields[@"type"] = @"reset"; break;
        default: fields[@"type"] = @"sysex"; fields[@"length"] = @(length); break; // the rest of a long one
    }
    return fields;
}

NSString *guest_midi_line(NSDictionary *description) {
    NSMutableString *line = [NSMutableString stringWithFormat:@"%@  %@", description[@"bytes"], description[@"type"]];
    for (NSString *key in @[@"channel", @"note", @"velocity", @"pressure", @"controller", @"program", @"value",
            @"song", @"length"]) {
        if (description[key] != nil)
            [line appendFormat:@" %@=%@", key, description[key]];
    }
    return line;
}

bool guest_midi_server_gone(int32_t status) {
    switch (status) {
        case -10830: // kMIDIInvalidClient
        case -10831: // kMIDIInvalidPort
        case -10837: // kMIDINoCurrentSetup
        case -10838: // kMIDIMessageSendErr
        case -10839: // kMIDIServerStartErr
            return true;
    }
    return false;
}

// --- The host fault log ---

#define FAULT_LINE_LIMIT 300

NSString *guest_fault_log_last(NSData *data, NSDate **date) {
    if (date != NULL)
        *date = nil;
    const uint8_t *bytes = data.bytes;
    NSUInteger end = data.length;
    while (end > 0 && (bytes[end - 1] == '\n' || bytes[end - 1] == '\r' || bytes[end - 1] == '\0'))
        end--;
    if (end == 0)
        return nil;
    NSUInteger start = end;
    while (start > 0 && bytes[start - 1] != '\n')
        start--;
    NSUInteger digits = start;
    while (digits < end && digits - start < 20 && bytes[digits] >= '0' && bytes[digits] <= '9')
        digits++;
    NSUInteger text = start;
    if (digits > start && digits < end && bytes[digits] == ' ') {
        unsigned long long seconds = 0;
        for (NSUInteger i = start; i < digits; i++)
            seconds = seconds * 10 + (bytes[i] - '0');
        if (date != NULL)
            *date = [NSDate dateWithTimeIntervalSince1970:(NSTimeInterval) seconds];
        text = digits + 1;
    }
    NSMutableString *line = [NSMutableString string];
    for (NSUInteger i = text; i < end && line.length < FAULT_LINE_LIMIT; i++)
        [line appendFormat:@"%c", bytes[i] >= 0x20 && bytes[i] < 0x7f ? bytes[i] : '?'];
    return line;
}

static id location_value(double value, bool valid) {
    return valid && isfinite(value) ? @(value) : [NSNull null];
}

NSDictionary *guest_location_json(const struct guest_location_fix *fix, double now) {
    if (fix == NULL || !(fix->horizontal_accuracy >= 0) || !isfinite(fix->latitude) || !isfinite(fix->longitude) ||
            fabs(fix->latitude) > 90 || fabs(fix->longitude) > 180)
        return nil;
    NSMutableDictionary *json = [NSMutableDictionary dictionary];
    json[@"latitude"] = @(fix->latitude);
    json[@"longitude"] = @(fix->longitude);
    json[@"accuracy"] = location_value(fix->horizontal_accuracy, true);
    bool altitude = fix->vertical_accuracy > 0;
    json[@"altitude"] = location_value(fix->altitude, altitude);
    json[@"vertical_accuracy"] = location_value(fix->vertical_accuracy, altitude);
    bool speed = fix->speed >= 0;
    json[@"speed"] = location_value(fix->speed, speed);
    json[@"speed_accuracy"] = location_value(fix->speed_accuracy, speed && fix->speed_accuracy >= 0);
    bool course = fix->course >= 0;
    json[@"course"] = location_value(fix->course, course);
    json[@"course_accuracy"] = location_value(fix->course_accuracy, course && fix->course_accuracy >= 0);
    json[@"floor"] = fix->has_floor ? @(fix->floor) : [NSNull null];
    NSISO8601DateFormatter *format = [NSISO8601DateFormatter new];
    format.formatOptions = NSISO8601DateFormatWithInternetDateTime | NSISO8601DateFormatWithFractionalSeconds;
    format.timeZone = [NSTimeZone timeZoneForSecondsFromGMT:0];
    json[@"timestamp"] = [format stringFromDate:[NSDate dateWithTimeIntervalSince1970:fix->timestamp]];
    double age = now - fix->timestamp;
    json[@"age"] = @(age > 0 ? round(age * 1000) / 1000 : 0);
    if (fix->simulated >= 0)
        json[@"simulated"] = @(fix->simulated != 0);
    return json;
}

// --- termios say -v and termios haptic -d ---

NSUInteger guest_voice_index(NSArray<NSDictionary *> *voices, NSString *wanted, NSString *language) {
    if (wanted.length == 0)
        return NSNotFound;
    for (NSUInteger i = 0; i < voices.count; i++) {
        if ([voices[i][@"identifier"] isEqual:wanted])
            return i;
    }
    for (NSUInteger i = 0; i < voices.count; i++) {
        NSString *name = voices[i][@"name"], *voiceLanguage = voices[i][@"language"];
        if (![name isKindOfClass:NSString.class] || [name caseInsensitiveCompare:wanted] != NSOrderedSame)
            continue;
        if (language != nil && !([voiceLanguage isKindOfClass:NSString.class] &&
                [voiceLanguage.lowercaseString hasPrefix:language.lowercaseString]))
            continue;
        return i;
    }
    return NSNotFound;
}

bool guest_parse_haptic_ms(const char *text, long *ms) {
    if (text == NULL || *text < '0' || *text > '9')
        return false;
    char *end = NULL;
    errno = 0;
    long value = strtol(text, &end, 10);
    if (errno != 0 || *end != '\0' || value < 1 || value > GUEST_HAPTIC_MAX_MS)
        return false;
    *ms = value;
    return true;
}

// --- termios camera --list ---

NSDictionary *guest_camera_entry(NSString *identifier, NSString *deviceType, long position, NSString *name) {
    static NSDictionary<NSString *, NSString *> *types;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        types = @{@"WideAngleCamera": @"wide-angle", @"UltraWideCamera": @"ultra-wide",
                @"TelephotoCamera": @"telephoto", @"DualCamera": @"dual", @"DualWideCamera": @"dual-wide",
                @"TripleCamera": @"triple", @"TrueDepthCamera": @"true-depth", @"LiDARDepthCamera": @"lidar-depth"};
    });
    NSString *prefix = @"AVCaptureDeviceTypeBuiltIn", *type = deviceType ?: @"";
    if ([type hasPrefix:prefix])
        type = types[[type substringFromIndex:prefix.length]] ?: type;
    // AVCaptureDevicePosition: 1 back, 2 front.
    NSString *where = position == 1 ? @"back" : position == 2 ? @"front" : @"unspecified";
    return @{@"id": identifier ?: @"", @"position": where, @"type": type, @"name": name ?: @""};
}

// The helpers below use guest_clean_text and guest_clean_line, which exist in
// the guest builds only.
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

NSArray<NSDictionary *> *guest_camera_sizes(NSArray<NSArray<NSNumber *> *> *sizes) {
    NSMutableSet<NSString *> *seen = [NSMutableSet set];
    NSMutableArray<NSDictionary *> *out = [NSMutableArray array];
    for (NSArray *size in sizes) {
        if (![size isKindOfClass:NSArray.class] || size.count != 2 || ![size[0] isKindOfClass:NSNumber.class] ||
                ![size[1] isKindOfClass:NSNumber.class])
            continue;
        double width = [size[0] doubleValue], height = [size[1] doubleValue];
        if (!(width >= 1 && height >= 1 && width <= 1e6 && height <= 1e6) || width != floor(width) ||
                height != floor(height))
            continue;
        NSString *key = [NSString stringWithFormat:@"%.0fx%.0f", width, height];
        if ([seen containsObject:key])
            continue;
        [seen addObject:key];
        [out addObject:@{@"width": @((long) width), @"height": @((long) height)}];
    }
    [out sortUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) {
        double area_a = [a[@"width"] doubleValue] * [a[@"height"] doubleValue];
        double area_b = [b[@"width"] doubleValue] * [b[@"height"] doubleValue];
        if (area_a != area_b)
            return area_a > area_b ? NSOrderedAscending : NSOrderedDescending;
        return [b[@"width"] compare:a[@"width"]];
    }];
    return out;
}

// --- termios toast ---

NSString *guest_toast_text(NSString *text) {
    NSString *clean = [guest_clean_text(text ?: @"", true, 0) stringByReplacingOccurrencesOfString:@"\t"
            withString:@" "];
    // Line and paragraph separators count as line breaks.
    clean = [[clean componentsSeparatedByCharactersInSet:
            [NSCharacterSet characterSetWithCharactersInString:@"\r\u2028\u2029"]] componentsJoinedByString:@"\n"];
    clean = [clean stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    NSArray<NSString *> *lines = [clean componentsSeparatedByString:@"\n"];
    bool cut = false;
    if (lines.count > GUEST_TOAST_MAX_LINES) {
        lines = [lines subarrayWithRange:NSMakeRange(0, GUEST_TOAST_MAX_LINES)];
        cut = true;
    }
    clean = [lines componentsJoinedByString:@"\n"];
    if (clean.length > GUEST_TOAST_MAX_CHARS) {
        clean = [clean substringToIndex:[clean rangeOfComposedCharacterSequenceAtIndex:GUEST_TOAST_MAX_CHARS].location];
        cut = true;
    }
    if (cut)
        clean = [[clean stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet]
                stringByAppendingString:@"…"];
    return clean;
}

bool guest_parse_color(const char *text, uint32_t *argb) {
    if (text == NULL)
        return false;
    size_t length = strlen(text);
    if (text[0] == '#') {
        if (length != 7 && length != 9)
            return false;
        uint32_t value = 0;
        for (size_t i = 1; i < length; i++) {
            int c = (unsigned char) text[i];
            if (!isxdigit(c))
                return false;
            value = value << 4 | (uint32_t) (isdigit(c) ? c - '0' : tolower(c) - 'a' + 10);
        }
        *argb = length == 7 ? 0xff000000u | value : value;
        return true;
    }
    static const struct {
        const char *name;
        uint32_t argb;
    } names[] = {
        {"black", 0xff000000}, {"darkgray", 0xff444444}, {"gray", 0xff888888}, {"lightgray", 0xffcccccc},
        {"white", 0xffffffff}, {"red", 0xffff0000}, {"green", 0xff00ff00}, {"blue", 0xff0000ff},
        {"yellow", 0xffffff00}, {"cyan", 0xff00ffff}, {"magenta", 0xffff00ff}, {"aqua", 0xff00ffff},
        {"fuchsia", 0xffff00ff}, {"darkgrey", 0xff444444}, {"grey", 0xff888888}, {"lightgrey", 0xffcccccc},
        {"lime", 0xff00ff00}, {"maroon", 0xff800000}, {"navy", 0xff000080}, {"olive", 0xff808000},
        {"purple", 0xff800080}, {"silver", 0xffc0c0c0}, {"teal", 0xff008080},
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (strcasecmp(text, names[i].name) == 0) {
            *argb = names[i].argb;
            return true;
        }
    }
    return false;
}

static double relative_luminance(uint32_t rgb) {
    double channels[3] = {((rgb >> 16) & 0xff) / 255.0, ((rgb >> 8) & 0xff) / 255.0, (rgb & 0xff) / 255.0};
    for (int i = 0; i < 3; i++)
        channels[i] = channels[i] <= 0.03928 ? channels[i] / 12.92 : pow((channels[i] + 0.055) / 1.055, 2.4);
    return 0.2126 * channels[0] + 0.7152 * channels[1] + 0.0722 * channels[2];
}

double guest_contrast_ratio(uint32_t a, uint32_t b) {
    double la = relative_luminance(a), lb = relative_luminance(b);
    return (fmax(la, lb) + 0.05) / (fmin(la, lb) + 0.05);
}

uint32_t guest_toast_text_color(uint32_t background, bool asked, uint32_t foreground, bool *ignored) {
    *ignored = false;
    if (asked && guest_contrast_ratio(background, foreground) >= GUEST_TOAST_MIN_CONTRAST)
        return foreground & 0xffffff;
    *ignored = asked;
    return guest_contrast_ratio(background, 0x000000) >= guest_contrast_ratio(background, 0xffffff) ? 0x000000 : 0xffffff;
}

// --- termios sms ---

NSArray<NSString *> *guest_sms_recipients(const char *text, NSString **error) {
    NSMutableArray<NSString *> *numbers = [NSMutableArray array];
    NSString *list = text != NULL ? [NSString stringWithUTF8String:text] : nil;
    if (list == nil) {
        *error = @"no recipient";
        return nil;
    }
    for (NSString *entry in [list componentsSeparatedByString:@","]) {
        NSString *number = [[entry stringByReplacingOccurrencesOfString:@" " withString:@""]
                stringByReplacingOccurrencesOfString:@"-" withString:@""];
        if (number.length == 0) {
            *error = @"an empty recipient";
            return nil;
        }
        if ([number rangeOfCharacterFromSet:[NSCharacterSet characterSetWithCharactersInString:@"*#"]].location !=
                NSNotFound) {
            *error = @"a service code (* or #) is not a recipient";
            return nil;
        }
        bool digits = false, valid = true;
        for (NSUInteger i = 0; i < number.length && valid; i++) {
            unichar c = [number characterAtIndex:i];
            if (c >= '0' && c <= '9')
                digits = true;
            else if (!(c == '+' && i == 0))
                valid = false;
        }
        if (!valid || !digits) {
            *error = @"not a phone number: digits, a leading +, spaces and hyphens";
            return nil;
        }
        if (number.length > GUEST_SMS_NUMBER_MAX || entry.length > GUEST_SMS_NUMBER_MAX + 16) {
            *error = @"not a phone number: too long";
            return nil;
        }
        if (numbers.count >= GUEST_SMS_MAX_RECIPIENTS) {
            *error = [NSString stringWithFormat:@"at most %d recipients", GUEST_SMS_MAX_RECIPIENTS];
            return nil;
        }
        [numbers addObject:number];
    }
    return numbers;
}

NSString *guest_sms_text(NSString *text, NSString **error) {
    NSString *clean = guest_clean_text(text ?: @"", false, 0);
    if (clean.length > GUEST_SMS_TEXT_MAX) {
        *error = [NSString stringWithFormat:@"the text is longer than %d characters", GUEST_SMS_TEXT_MAX];
        return nil;
    }
    if ([clean stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet].length == 0) {
        *error = @"no text to send";
        return nil;
    }
    return clean;
}

// --- termios contacts --all ---

NSArray<NSDictionary *> *guest_contact_list(NSArray<NSDictionary *> *contacts) {
    NSMutableArray<NSDictionary *> *out = [NSMutableArray array];
    for (NSDictionary *contact in contacts) {
        if (![contact isKindOfClass:NSDictionary.class])
            continue;
        NSString *name = [contact[@"name"] isKindOfClass:NSString.class] ? contact[@"name"] : @"";
        NSArray *numbers = [contact[@"numbers"] isKindOfClass:NSArray.class] ? contact[@"numbers"] : @[];
        NSString *number = nil;
        for (id candidate in numbers) {
            if ([candidate isKindOfClass:NSString.class] && guest_clean_line(candidate, 200).length > 0) {
                number = guest_clean_line(candidate, 200);
                break;
            }
        }
        if (number == nil)
            continue;
        [out addObject:@{@"name": guest_clean_line(name, 200), @"number": number}];
    }
    [out sortWithOptions:NSSortStable usingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) {
        return [a[@"name"] compare:b[@"name"]
                options:NSCaseInsensitiveSearch | NSDiacriticInsensitiveSearch | NSNumericSearch];
    }];
    return out;
}

#endif
