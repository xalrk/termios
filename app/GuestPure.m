// Pure helpers for the guest commands: no UIKit, no kernel state, so they
// can be unit-tested on a Mac (tests/guest-commands/unit.m).

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>
#import "GuestPure.h"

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
    static NSSet<NSString *> *denied;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        denied = [NSSet setWithArray:@[@"shortcuts", @"workflow", @"livecontainer", @"livecontainer2",
                @"livecontainer3", @"sidestore", @"altstore", @"itms-services", @"prefs", @"app-prefs",
                @"termios", @"file", @"javascript", @"data", @"blob", @"about"]];
    });
    NSString *scheme = url.scheme.lowercaseString;
    if (url == nil || scheme.length == 0)
        return @"not a URL";
    if ([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"])
        return url.host.length > 0 ? nil : @"no host in the URL";
    if ([denied containsObject:scheme])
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

NSData *guest_json_line(NSDictionary *object) {
    NSJSONWritingOptions options = NSJSONWritingSortedKeys;
    if (@available(iOS 13.0, macOS 10.15, *))
        options |= NSJSONWritingWithoutEscapingSlashes;
    NSData *data = [NSJSONSerialization isValidJSONObject:object] ?
            [NSJSONSerialization dataWithJSONObject:object options:options error:nil] : nil;
    if (data == nil)
        data = [@"{\"error\":\"output is not valid JSON\"}" dataUsingEncoding:NSUTF8StringEncoding];
    NSMutableData *line = [data mutableCopy];
    [line appendBytes:"\n" length:1];
    return line;
}

static bool private_ipv4(struct in_addr address) {
    uint32_t a = ntohl(address.s_addr);
    return (a >> 24) == 127 || (a >> 24) == 10 || (a >> 20) == 0xac1 || (a >> 16) == 0xc0a8 ||
            (a >> 16) == 0xa9fe || a == 0;
}

bool guest_local_host(NSString *host) {
    NSString *name = host.lowercaseString;
    if ([name hasPrefix:@"["] && [name hasSuffix:@"]"])
        name = [name substringWithRange:NSMakeRange(1, name.length - 2)];
    struct in_addr v4;
    if (inet_pton(AF_INET, name.UTF8String, &v4) == 1)
        return private_ipv4(v4);
    struct in6_addr v6;
    if (inet_pton(AF_INET6, name.UTF8String, &v6) == 1) {
        const uint8_t *b = v6.s6_addr;
        if (IN6_IS_ADDR_V4MAPPED(&v6)) {
            struct in_addr mapped;
            memcpy(&mapped, b + 12, 4);
            return private_ipv4(mapped);
        }
        return IN6_IS_ADDR_LOOPBACK(&v6) || (b[0] & 0xfe) == 0xfc || (b[0] == 0xfe && (b[1] & 0xc0) == 0x80);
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
    if (end == rest || *end != '\0' || w < 100 || h < 100 || w > 4096 || h > 4096)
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

#endif
