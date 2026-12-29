// Unit tests for the pure guest-command helpers (app/GuestPure.m), the
// Shortcuts actions' worker (app/ShortcutsRunPure.m) and termios sessions
// (app/SessionsPure.m). Built and run on a Mac
// by .github/workflows/guest-commands-tests.yml:
//   clang -fobjc-arc -Wno-missing-field-initializers -DGUEST_ARM64=1 -Iapp -framework Foundation \
//       app/GuestPure.m app/GuestPolicyCore.c app/ShortcutsRunPure.m app/SessionsPure.m tests/guest-commands/unit.m -o unit && ./unit

#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#import <Security/SecBase.h>
#import "GuestPure.h"
#import "ShortcutsRun.h"
#import "SessionsPure.h"
#import "RootsImport.h"

static int failures, checks;

static void check(bool ok, const char *name) {
    checks++;
    if (!ok)
        failures++;
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
}

typedef struct {
    int count;
    char *positional[16];
    char letters[16];
    const char *values[16];
    int options;
} parsed;

static parsed parse(const char *spec, int argc, const char **argv) {
    __block parsed result = {0};
    result.count = guest_parse_options(argc, (char **) argv, spec, ^bool(char option, const char *value) {
        if (option == 'T') {
            double seconds;
            if (!guest_parse_timeout(value, &seconds))
                return false;
        }
        result.letters[result.options] = option;
        result.values[result.options] = value;
        result.options++;
        return true;
    }, result.positional);
    return result;
}

static void test_options(void) {
    const char *a[] = {"cmd", "-t", "title", "file1", "file2"};
    parsed p = parse("t:", 5, a);
    check(p.count == 2 && p.options == 1 && p.letters[0] == 't' && !strcmp(p.values[0], "title") &&
            !strcmp(p.positional[0], "file1"), "options before positionals");
    const char *b[] = {"cmd", "file1", "-t", "title"};
    p = parse("t:", 4, b);
    check(p.count == 1 && p.options == 1 && !strcmp(p.positional[0], "file1"), "options after positionals");
    const char *c[] = {"cmd", "--", "-t", "x"};
    p = parse("t:", 4, c);
    check(p.count == 2 && p.options == 0 && !strcmp(p.positional[0], "-t"), "-- ends options");
    // The option specs of termios open, shortcut and preview, each with "--"
    // before an operand that starts with a dash.
    const char *open_args[] = {"open", "-a", "--", "-x:y"};
    p = parse("a", 4, open_args);
    check(p.count == 1 && p.options == 1 && !strcmp(p.positional[0], "-x:y"), "open accepts --");
    const char *shortcut_args[] = {"shortcut", "-w", "5", "--", "-My Shortcut"};
    p = parse("i:f:w:p", 5, shortcut_args);
    check(p.count == 1 && p.options == 1 && !strcmp(p.positional[0], "-My Shortcut"), "shortcut accepts --");
    const char *preview_args[] = {"preview", "-c", "-T", "5", "--", "--", "-s"};
    p = parse("s:e:w:T:ckp", 7, preview_args);
    check(p.count == 2 && p.options == 2 && !strcmp(p.positional[0], "--") && !strcmp(p.positional[1], "-s"),
            "preview accepts --, and a second -- is an operand");
    const char *d[] = {"cmd", "-x"};
    check(parse("t:", 2, d).count == -1, "unknown option is a usage error");
    const char *e[] = {"cmd", "-t"};
    check(parse("t:", 2, e).count == -1, "missing value is a usage error");
    const char *f[] = {"cmd", "-T", "0"};
    check(parse("T:", 3, f).count == -1, "-T 0 is rejected");
    const char *g[] = {"cmd", "-T", "2.5", "-"};
    p = parse("T:", 4, g);
    check(p.count == 1 && !strcmp(p.positional[0], "-"), "a lone dash is positional");
    const char *h[] = {"cmd", "-tx"};
    check(parse("t:", 2, h).count == -1, "combined letters are not accepted");
    double seconds = 0;
    check(guest_parse_seconds("0", &seconds) && seconds == 0, "seconds accepts 0");
    check(!guest_parse_seconds("-1", &seconds) && !guest_parse_seconds("1x", &seconds) &&
            !guest_parse_seconds("", &seconds) && !guest_parse_seconds("nan", &seconds), "seconds rejects junk");
    check(guest_parse_timeout("600", &seconds) && seconds == 600 && !guest_parse_timeout("0", &seconds),
            "timeout must be positive");
}

static bool allowed(NSString *url, bool other_apps) {
    return guest_url_refusal([NSURL URLWithString:url], other_apps) == nil;
}

static void test_url_policy(void) {
    check(allowed(@"https://example.com/x", false) && allowed(@"http://127.0.0.1:8000/", false), "http and https");
    check(!allowed(@"https:///nohost", false), "https without a host");
    check(!allowed(@"mailto:a@example.com", false) && allowed(@"mailto:a@example.com", true), "-a for other schemes");
    NSArray *denied = @[@"shortcuts://run-shortcut?name=x", @"workflow://x", @"livecontainer://install?url=x",
            @"LiveContainer2://x", @"livecontainer3://x", @"sidestore://install?url=x", @"altstore://x",
            @"itms-services://?action=download-manifest", @"prefs:root=General", @"App-Prefs:root",
            @"termios://x-callback/shortcut/1/success", @"file:///etc/passwd", @"javascript:alert(1)",
            @"data:text/html,x", @"blob:https://x/y", @"about:blank",
            @"apple-magnifier://install?url=https://h/x.ipa", @"itms-beta://x", @"esign://x", @"scarlet://x",
            @"feather://x", @"ksign://x", @"altstore-classic://x", @"ictrl://x"];
    bool all = true;
    for (NSString *url in denied)
        all = all && !allowed(url, true);
    check(all, "hard-denied schemes refused even with -a");
    check(!allowed(@"no scheme", true) && guest_url_refusal(nil, true) != nil, "not a URL");
}

static void test_text(void) {
    NSString *raw = [NSString stringWithFormat:@"a%Cb%C[31mc\nd\te%Cf%C", (unichar) 0x01, (unichar) 0x1b,
            (unichar) 0x202e, (unichar) 0x85];
    NSString *clean = guest_clean_text(raw, false, 0);
    check([clean isEqualToString:[NSString stringWithFormat:@"ab[31mc\nd\te%Cf", (unichar) 0x202e]],
            "control characters removed, newline and tab kept");
    clean = guest_clean_text([NSString stringWithFormat:@"x%Cy%Cz%Cw", (unichar) 0x202e, (unichar) 0x2066,
            (unichar) 0x200f], true, 0);
    check([clean isEqualToString:@"xyzw"], "bidirectional characters removed");
    clean = guest_clean_line([NSString stringWithFormat:@" Calculator\ncom.apple.calc\t%C%Cx  y%C ",
            (unichar) 0x2028, (unichar) 0x202e, (unichar) 0x85], 0);
    check([clean isEqualToString:@"Calculator com.apple.calc x y"], "single-line cleaner flattens and collapses");
    check([guest_clean_line(@"abcdef", 3) isEqualToString:@"abc…"], "single-line cleaner shortens");
    clean = guest_clean_text(@"abcdefghij", true, 4);
    check([clean isEqualToString:@"abcd…"], "text shortened with an ellipsis");
    clean = guest_clean_text([NSString stringWithFormat:@"ab%@cd", @"\U0001F600"], false, 3);
    check([clean isEqualToString:@"ab…"], "shortening never splits a composed character");
    check([guest_query_value(@"a b&c=d/e?f:g~h") isEqualToString:@"a%20b%26c%3Dd%2Fe%3Ff%3Ag~h"],
            "query values encode everything but unreserved");
    check([guest_string("plain") isEqualToString:@"plain"] && guest_string("\xff\xfe") != nil,
            "arguments that are not UTF-8 still convert");
    const char *argv0[] = {"/usr/local/bin/termios-open"};
    check(!strcmp(guest_command_name((char **) argv0), "termios-open"), "command name from argv[0]");
    const char *help[] = {"x", "-h"};
    check(guest_wants_help(2, (char **) help) && !guest_wants_help(1, (char **) help), "help flag");
}

static void test_json(void) {
    NSData *line = guest_json_line(@{@"b": @1, @"a": @"x/y"});
    NSString *text = [[NSString alloc] initWithData:line encoding:NSUTF8StringEncoding];
    check([text isEqualToString:@"{\"a\":\"x/y\",\"b\":1}\n"], "JSON line with sorted keys and unescaped slashes");
    line = guest_json_line(@{@"n": @(NAN), @"list": @[@(INFINITY), @2]});
    text = [[NSString alloc] initWithData:line encoding:NSUTF8StringEncoding];
    check([text isEqualToString:@"{\"list\":[null,2],\"n\":null}\n"], "non-finite numbers become null");
    line = guest_json_line(@{@"d": [NSDate date]});
    text = [[NSString alloc] initWithData:line encoding:NSUTF8StringEncoding];
    check([text hasPrefix:@"{\"error\""] && [text hasSuffix:@"\n"], "invalid JSON becomes an error object");
    line = guest_json_line(@{@"t": [NSString stringWithFormat:@"a%C2Jb%Cc%Cd%Ce", (unichar) 0x9b, (unichar) 0x7f,
            (unichar) 0x2028, (unichar) 0x202e]});
    text = [[NSString alloc] initWithData:line encoding:NSUTF8StringEncoding];
    check([text isEqualToString:@"{\"t\":\"a\\u009b2Jb\\u007fc\\u2028d\\u202ee\"}\n"],
            "C1, DEL, separators and bidirectional controls escaped");
    check([NSJSONSerialization JSONObjectWithData:line options:0 error:nil] != nil, "escaped line still parses");
}

static void test_hosts(void) {
    NSArray *local = @[@"127.0.0.1", @"localhost", @"app.localhost", @"printer.local", @"intranet", @"10.1.2.3",
            @"172.16.0.1", @"172.31.255.255", @"192.168.1.1", @"169.254.0.5", @"[::1]", @"::1", @"fd00::1",
            @"fe80::1", @"::ffff:192.168.0.1", @"0.0.0.0", @"localhost.", @"printer.local.", @"::", @"[::]",
            @"100.64.0.1", @"100.127.255.254", @"127.1", @"0x7f.0.0.1", @"0.1.2.3", @""];
    NSArray *remote = @[@"example.com", @"8.8.8.8", @"172.32.0.1", @"2001:db8::1", @"::ffff:8.8.8.8",
            @"example.com.", @"100.128.0.1", @"100.63.255.255", @"deadbeef.example"];
    bool ok = true;
    for (NSString *host in local)
        ok = ok && guest_local_host(host);
    check(ok, "local hosts recognised");
    ok = true;
    for (NSString *host in remote)
        ok = ok && !guest_local_host(host);
    check(ok, "public hosts not local");
}


// A zip archive with stored entries, enough for the package parser.
static NSData *zip_with(NSArray<NSArray *> *entries, NSData *trailer) {
    NSMutableData *zip = [NSMutableData data], *directory = [NSMutableData data];
    void (^u16)(NSMutableData *, uint16_t) = ^(NSMutableData *d, uint16_t v) { uint8_t b[2] = {v, v >> 8}; [d appendBytes:b length:2]; };
    void (^u32)(NSMutableData *, uint32_t) = ^(NSMutableData *d, uint32_t v) {
        uint8_t b[4] = {v, v >> 8, v >> 16, v >> 24}; [d appendBytes:b length:4]; };
    for (NSArray *entry in entries) {
        NSData *name = [entry[0] dataUsingEncoding:NSUTF8StringEncoding], *content = entry[1];
        uint32_t offset = (uint32_t) zip.length;
        u32(zip, 0x04034b50); u16(zip, 20); u16(zip, 0); u16(zip, 0); u16(zip, 0); u16(zip, 0); u32(zip, 0);
        u32(zip, (uint32_t) content.length); u32(zip, (uint32_t) content.length);
        u16(zip, (uint16_t) name.length); u16(zip, 0); [zip appendData:name]; [zip appendData:content];
        u32(directory, 0x02014b50); u16(directory, 20); u16(directory, 20); u16(directory, 0); u16(directory, 0);
        u16(directory, 0); u16(directory, 0); u32(directory, 0); u32(directory, (uint32_t) content.length);
        u32(directory, (uint32_t) content.length); u16(directory, (uint16_t) name.length); u16(directory, 0);
        u16(directory, 0); u16(directory, 0); u16(directory, 0); u32(directory, 0); u32(directory, offset);
        [directory appendData:name];
    }
    uint32_t start = (uint32_t) zip.length;
    [zip appendData:directory];
    u32(zip, 0x06054b50); u16(zip, 0); u16(zip, 0); u16(zip, (uint16_t) entries.count);
    u16(zip, (uint16_t) entries.count); u32(zip, (uint32_t) directory.length); u32(zip, start); u16(zip, 0);
    if (trailer != nil)
        [zip appendData:trailer];
    return zip;
}

static NSDictionary *package_from(NSData *zip, NSString **folder, NSString **error) {
    NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
    [zip writeToFile:path atomically:NO];
    int fd = open(path.fileSystemRepresentation, O_RDONLY);
    NSDictionary *info = guest_package_info(fd, folder, error);
    close(fd);
    unlink(path.fileSystemRepresentation);
    return info;
}

static void test_package(void) {
    NSData *plist = [NSPropertyListSerialization dataWithPropertyList:@{@"CFBundleIdentifier": @"com.example.a"}
            format:NSPropertyListXMLFormat_v1_0 options:0 error:nil];
    NSData *empty = [NSData data];
    NSString *folder = nil, *error = nil;
    NSDictionary *info = package_from(zip_with(@[@[@"Payload/A.app/Info.plist", plist],
            @[@"Payload/A.app/A", empty]], nil), &folder, &error);
    check([info[@"CFBundleIdentifier"] isEqualToString:@"com.example.a"] && [folder isEqualToString:@"A.app"],
            "package: the app's Info.plist is read");
    check(package_from(zip_with(@[@[@"Payload/A.app/Info.plist", plist], @[@"Payload/A.app/Info.plist", plist]], nil),
            &folder, &error) == nil, "package: an entry listed twice is refused");
    check(package_from(zip_with(@[@[@"Payload/Z.app/Info.plist", plist], @[@"Payload/A.app/Info.plist", plist]], nil),
            &folder, &error) == nil, "package: two apps are refused");
    check(package_from(zip_with(@[@[@"Payload/A.app/../x", empty], @[@"Payload/A.app/Info.plist", plist]], nil),
            &folder, &error) == nil, "package: '..' in a name is refused");
    check(package_from(zip_with(@[@[@"Payload/A.app/Info.plist", plist]], [@"extra" dataUsingEncoding:NSUTF8StringEncoding]),
            &folder, &error) == nil, "package: data after the archive is refused");
    check(package_from([@"not a zip" dataUsingEncoding:NSUTF8StringEncoding], &folder, &error) == nil,
            "package: not a zip");
    check(package_from(zip_with(@[@[@"Payload/A.app/A", empty]], nil), &folder, &error) == nil,
            "package: no Info.plist");
}

static void test_managed_decision(void) {
    const char *ours = "#!/bin/sh\n# Termios-managed: termux-open\nexec x\n";
    const char *placeholder = "# Placeholder for the command 'x' provided by the app.\n";
    const char *theirs = "#!/bin/sh\necho my own script\n";
    check(guest_managed_decision(false, false, 0, NULL, 0) == GUEST_MANAGED_CREATE, "managed: absent is created");
    check(guest_managed_decision(true, true, strlen(ours), ours, strlen(ours)) == GUEST_MANAGED_REPLACE,
            "managed: a marked file is replaced");
    check(guest_managed_decision(true, true, strlen(placeholder), placeholder, strlen(placeholder)) ==
            GUEST_MANAGED_REPLACE, "managed: the old placeholder is replaced");
    const char *shebang_placeholder = "#!/bin/sh\n# Placeholder for the command 'x' provided by the app (Termios-managed).\n";
    check(guest_managed_decision(true, true, strlen(shebang_placeholder), shebang_placeholder,
            strlen(shebang_placeholder)) == GUEST_MANAGED_REPLACE, "managed: the placeholder with #! is replaced");
    check(guest_managed_decision(true, true, strlen(theirs), theirs, strlen(theirs)) == GUEST_MANAGED_LEAVE,
            "managed: someone else's file is left");
    check(guest_managed_decision(true, false, 0, NULL, 0) == GUEST_MANAGED_LEAVE,
            "managed: a FIFO, device, directory or symlink is left");
    check(guest_managed_decision(true, true, GUEST_MANAGED_READ_LIMIT + 1, ours, strlen(ours)) == GUEST_MANAGED_LEAVE,
            "managed: a large file is left, marker or not");
    check(guest_managed_decision(true, true, 10, NULL, 0) == GUEST_MANAGED_LEAVE, "managed: an unreadable file is left");
    char late[1024];
    memset(late, 'x', sizeof(late));
    memcpy(late + 600, "Termios-managed", 15);
    check(guest_managed_decision(true, true, sizeof(late), late, sizeof(late)) == GUEST_MANAGED_LEAVE,
            "managed: the marker counts only in the first 512 bytes");
    const char *old_clipboard = "#!/bin/sh\n# Clipboard commands of other systems, for programs and scripts that call\n"
            "# them, on top of /dev/clipboard (the iOS clipboard, text only). Installed by\n";
    check(guest_managed_decision(true, true, strlen(old_clipboard), old_clipboard, strlen(old_clipboard)) ==
            GUEST_MANAGED_REPLACE, "managed: the clipboard commands of earlier versions are replaced");
}

// termios clipboard -t TYPE, termios clipboard types, and the image check of
// termios clipboard set.
static void test_clipboard_types(void) {
    const char *text[] = {"text", "text/plain", "text/plain;charset=utf-8", "text/plain; charset=UTF-8",
            "UTF8_STRING", "STRING", "TEXT"};
    bool all = true;
    for (size_t i = 0; i < sizeof(text) / sizeof(text[0]); i++)
        all = all && guest_clipboard_kind(text[i], false) == GUEST_CLIP_TEXT &&
                guest_clipboard_kind(text[i], true) == GUEST_CLIP_TEXT;
    check(all, "clipboard types: text names");
    check(guest_clipboard_kind("image/png", false) == GUEST_CLIP_IMAGE &&
            guest_clipboard_kind("image", false) == GUEST_CLIP_IMAGE, "clipboard types: reading an image as PNG");
    check(guest_clipboard_kind("image/jpeg", false) == GUEST_CLIP_UNKNOWN &&
            guest_clipboard_kind("image/jpeg", true) == GUEST_CLIP_IMAGE &&
            guest_clipboard_kind("image/", true) == GUEST_CLIP_UNKNOWN,
            "clipboard types: only PNG is offered, any image can be written");
    check(guest_clipboard_kind("text/html", false) == GUEST_CLIP_UNKNOWN &&
            guest_clipboard_kind("text/plain;charset=latin1", false) == GUEST_CLIP_UNKNOWN &&
            guest_clipboard_kind("TARGETS", false) == GUEST_CLIP_UNKNOWN &&
            guest_clipboard_kind("", false) == GUEST_CLIP_UNKNOWN && guest_clipboard_kind(NULL, true) == GUEST_CLIP_UNKNOWN,
            "clipboard types: other types are unknown");
    check([guest_clipboard_types(true, true) isEqual:@[@"text/plain;charset=utf-8", @"text/plain", @"image/png"]] &&
            [guest_clipboard_types(false, true) isEqual:@[@"image/png"]] &&
            guest_clipboard_types(false, false).count == 0, "clipboard types: the list for what is there");
    const unsigned char png[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n', 0};
    const unsigned char jpeg[] = {0xff, 0xd8, 0xff, 0xe0};
    const unsigned char heic[] = {0, 0, 0, 24, 'f', 't', 'y', 'p', 'h', 'e', 'i', 'c'};
    const unsigned char mp4[] = {0, 0, 0, 24, 'f', 't', 'y', 'p', 'i', 's', 'o', 'm'};
    check([guest_image_magic(png, sizeof(png)) isEqual:@"image/png"] &&
            [guest_image_magic(jpeg, sizeof(jpeg)) isEqual:@"image/jpeg"] &&
            [guest_image_magic((const unsigned char *) "GIF89a..", 8) isEqual:@"image/gif"] &&
            [guest_image_magic(heic, sizeof(heic)) isEqual:@"image/heic"] &&
            [guest_image_magic((const unsigned char *) "RIFF\0\0\0\0WEBP", 12) isEqual:@"image/webp"],
            "clipboard types: image formats from their first bytes");
    check(guest_image_magic(mp4, sizeof(mp4)) == nil && guest_image_magic(png, 4) == nil &&
            guest_image_magic((const unsigned char *) "hello", 5) == nil && guest_image_magic(NULL, 0) == nil,
            "clipboard types: text, video and short input are not images");
}

static int request(const char *text) {
    return guest_package_request(text, strlen(text), "127.0.0.1:4000", "/token/app.ipa");
}

static void test_package_request(void) {
    check(request("GET /token/app.ipa HTTP/1.1\r\nHost: 127.0.0.1:4000\r\n\r\n") == 200, "request: exact GET");
    check(request("POST /token/app.ipa HTTP/1.1\r\nHost: 127.0.0.1:4000\r\n\r\n") == 405, "request: POST");
    check(request("GET /token/app.ipa HTTP/1.1\r\nHost: localhost:4000\r\n\r\n") == 403, "request: other Host");
    check(request("GET /token/app.ipa HTTP/1.1\r\nHost: 127.0.0.1:4000\r\nOrigin: http://x\r\n\r\n") == 403,
            "request: Origin");
    check(request("GET /token/app.ipa HTTP/1.1\r\nHost: 127.0.0.1:4000\r\nReferer: http://x/\r\n\r\n") == 403,
            "request: Referer");
    check(request("GET /token/app.ipa HTTP/1.1\r\nHost: 127.0.0.1:4000\r\nSec-Fetch-Site: cross-site\r\n\r\n") == 403,
            "request: Sec-Fetch");
    check(request("GET /other HTTP/1.1\r\nHost: 127.0.0.1:4000\r\n\r\n") == 404, "request: other path");
    check(request("garbage") == 400, "request: malformed");
}

static void test_viewport_and_keys(void) {
    int w = 0, h = 0;
    check(guest_parse_viewport("390x844", &w, &h) && w == 390 && h == 844, "viewport parsed");
    check(!guest_parse_viewport("390", &w, &h) && !guest_parse_viewport("10x10", &w, &h) &&
            !guest_parse_viewport("390x844px", &w, &h) && !guest_parse_viewport("4096x4096", &w, &h),
            "bad or oversized viewports rejected");
    NSDictionary *enter = guest_key_event(@"enter");
    check([enter[@"key"] isEqualToString:@"Enter"] && [enter[@"keyCode"] intValue] == 13, "named key");
    NSDictionary *a = guest_key_event(@"a");
    check([a[@"code"] isEqualToString:@"KeyA"] && [a[@"keyCode"] intValue] == 65, "character key");
    check(guest_key_event(@"NoSuchKey") == nil, "unknown key");
}

// --- termios shortcut ---

static bool shortcut_parse(int argc, const char **argv, struct guest_shortcut_args *args) {
    *args = (struct guest_shortcut_args) {.seconds = 120};
    return guest_shortcut_parse(argc, (char **) argv, args);
}

static void test_shortcut_command(void) {
    struct guest_shortcut_args a;
    const char *plain[] = {"shortcut", "Backup"};
    check(shortcut_parse(2, plain, &a) && !strcmp(a.name, "Backup") && a.text == NULL && a.file == NULL &&
            !a.clipboard && a.seconds == 120, "shortcut: name only, default wait");
    const char *text[] = {"shortcut", "-i", "hello world", "-w", "5", "Say It"};
    check(shortcut_parse(6, text, &a) && !strcmp(a.name, "Say It") && !strcmp(a.text, "hello world") &&
            a.seconds == 5, "shortcut: -i and -w");
    const char *after[] = {"shortcut", "Say It", "-f", "notes.txt"};
    check(shortcut_parse(4, after, &a) && !strcmp(a.file, "notes.txt"), "shortcut: options after the name");
    const char *clip[] = {"shortcut", "-p", "Save"};
    check(shortcut_parse(3, clip, &a) && a.clipboard, "shortcut: -p");
    const char *dash[] = {"shortcut", "--", "-Odd Name"};
    check(shortcut_parse(3, dash, &a) && !strcmp(a.name, "-Odd Name"), "shortcut: -- before a dashed name");
    const char *none[] = {"shortcut"};
    check(!shortcut_parse(1, none, &a), "shortcut: no name is a usage error");
    const char *two[] = {"shortcut", "One", "Two"};
    check(!shortcut_parse(3, two, &a), "shortcut: two names is a usage error");
    const char *inputs[] = {"shortcut", "-i", "x", "-p", "Name"};
    check(!shortcut_parse(5, inputs, &a), "shortcut: two inputs is a usage error");
    const char *both[] = {"shortcut", "-i", "x", "-f", "y", "Name"};
    check(!shortcut_parse(6, both, &a), "shortcut: -i with -f is a usage error");
    const char *zero[] = {"shortcut", "-w", "0", "Name"};
    check(!shortcut_parse(4, zero, &a), "shortcut: -w 0 is a usage error");
    const char *word[] = {"shortcut", "-w", "soon", "Name"};
    check(!shortcut_parse(4, word, &a), "shortcut: -w needs a number");
    const char *missing[] = {"shortcut", "Name", "-i"};
    check(!shortcut_parse(3, missing, &a), "shortcut: -i without a value");
    const char *unknown[] = {"shortcut", "-x", "Name"};
    check(!shortcut_parse(3, unknown, &a), "shortcut: unknown option");

    NSURL *url = guest_shortcut_url(@"Log & Save", @"a=b&c?d #e", false, @"ID");
    NSURLComponents *parts = [NSURLComponents componentsWithURL:url resolvingAgainstBaseURL:NO];
    NSMutableDictionary *query = [NSMutableDictionary dictionary];
    for (NSURLQueryItem *item in parts.queryItems)
        query[item.name] = item.value;
    check([parts.scheme isEqualToString:@"shortcuts"] && [parts.host isEqualToString:@"x-callback-url"] &&
            [parts.path isEqualToString:@"/run-shortcut"], "shortcut URL: documented form");
    check(parts.queryItems.count == 6 && [query[@"name"] isEqualToString:@"Log & Save"] &&
            [query[@"input"] isEqualToString:@"text"] && [query[@"text"] isEqualToString:@"a=b&c?d #e"],
            "shortcut URL: name and text survive encoding");
    check([query[@"x-success"] isEqualToString:@"termios://x-callback/shortcut/ID/success"] &&
            [query[@"x-cancel"] isEqualToString:@"termios://x-callback/shortcut/ID/cancel"] &&
            [query[@"x-error"] isEqualToString:@"termios://x-callback/shortcut/ID/error"], "shortcut URL: callbacks");
    NSURL *clipboard = guest_shortcut_url(@"N", nil, true, @"ID");
    check([clipboard.query containsString:@"input=clipboard"] && ![clipboard.query containsString:@"text="],
            "shortcut URL: clipboard input");
    NSURL *bare = guest_shortcut_url(@"N", nil, false, @"ID");
    check(![bare.query containsString:@"input="], "shortcut URL: no input");

    bool cut = true;
    check([guest_utf8_prefix(@"short", 10, &cut) isEqualToString:@"short"] && !cut, "UTF-8 prefix: under the limit");
    check([guest_utf8_prefix(@"abcé", 4, &cut) isEqualToString:@"abc"] && cut,
            "UTF-8 prefix: never splits a character");
    check([guest_utf8_prefix(@"abéz", 4, &cut) isEqualToString:@"abé"] && cut,
            "UTF-8 prefix: keeps a whole character at the limit");
    check([guest_utf8_prefix(@"\U0001F600x", 2, &cut) isEqualToString:@""] && cut, "UTF-8 prefix: four-byte character");
}

// --- Shortcuts actions: the worker's pure parts ---

static TermiosRunRequest *command_request(NSString *command) {
    TermiosRunRequest *request = [TermiosRunRequest new];
    request.action = TermiosRunActionCommand;
    request.command = command;
    return request;
}

static void test_run_requests(void) {
    double timeout = -1;
    NSError *error = nil;
    TermiosRunRequest *request = command_request(@"echo hi; ls | wc -l");
    check(termios_run_check(request, &timeout, &error) && timeout == TERMIOS_RUN_DEFAULT_TIMEOUT,
            "run: default timeout");
    check([termios_run_argv(request) isEqualToArray:@[@"/bin/sh", @"-c", @"echo hi; ls | wc -l"]],
            "run: the command is one argument of the guest's sh");
    request.timeout = 15;
    check(termios_run_check(request, &timeout, &error) && timeout == 15, "run: the longest timeout");
    request.timeout = 16;
    check(!termios_run_check(request, &timeout, &error) && error.code == TermiosRunErrorInvalid &&
            [error.localizedDescription containsString:@"Open Terminal with Command"], "run: timeout over the limit");
    request.timeout = 0.5;
    check(!termios_run_check(request, &timeout, &error), "run: timeout under a second");
    request.timeout = NAN;
    check(!termios_run_check(request, &timeout, &error), "run: timeout not a number");
    request.timeout = 0;
    check(!termios_run_check(command_request(@"  \n "), &timeout, &error), "run: empty command");
    check(!termios_run_check(command_request(nil), &timeout, &error), "run: no command");
    check(!termios_run_check(command_request(@"echo a\0b"), &timeout, &error), "run: NUL in the command");
    NSString *large = [@"" stringByPaddingToLength:TERMIOS_RUN_COMMAND_LIMIT + 1 withString:@"x" startingAtIndex:0];
    check(!termios_run_check(command_request(large), &timeout, &error), "run: command over 64 KiB");
    request = command_request(@"pwd");
    request.workingDirectory = @"src";
    check(!termios_run_check(request, &timeout, &error), "run: relative working directory");
    request.workingDirectory = @"/root/src\n/etc";
    check(!termios_run_check(request, &timeout, &error), "run: line break in the working directory");
    request.workingDirectory = @"/root/my src";
    check(termios_run_check(request, &timeout, &error), "run: absolute working directory with a space");
    NSArray<NSString *> *there = termios_run_argv(request);
    check(there.count == 8 && ![there[2] containsString:@"my src"] && [there[4] isEqualToString:@"/root/my src"] &&
            [[there subarrayWithRange:NSMakeRange(5, 3)] isEqualToArray:@[@"/bin/sh", @"-c", @"pwd"]],
            "run: the new process changes to the working directory, outside the shell text");
    request.standardInput = [NSMutableData dataWithLength:TERMIOS_RUN_INPUT_LIMIT + 1];
    check(!termios_run_check(request, &timeout, &error), "run: input over 16 MiB");
    check(termios_run_input_size_error(0) == nil && termios_run_input_size_error(16 << 20) == nil &&
            termios_run_input_size_error(-1) == nil, "input size: up to 16 MiB, or unknown, passes");
    check(termios_run_input_size_error((16 << 20) + 1).code == TermiosRunErrorInvalid &&
            termios_run_input_size_error(2LL << 30) != nil, "input size: a larger file is refused before it is read");
    check(termios_run_input_limit() == TERMIOS_RUN_INPUT_LIMIT, "input size: the limit for a bounded read");

    TermiosRunRequest *script = [TermiosRunRequest new];
    script.action = TermiosRunActionScript;
    script.scriptPath = @"/root/bin/back up.sh";
    script.arguments = @[@"--all", @"$(reboot)", @"two words"];
    check(termios_run_check(script, &timeout, &error), "script: absolute path");
    NSArray<NSString *> *argv = termios_run_argv(script);
    check(argv.count == 7 && [argv[0] isEqualToString:@"/bin/sh"] && [argv[1] isEqualToString:@"-c"] &&
            ![argv[2] containsString:@"back up"] && [argv[3] isEqualToString:@"/root/bin/back up.sh"] &&
            [argv[5] isEqualToString:@"$(reboot)"] && [argv[6] isEqualToString:@"two words"],
            "script: path and arguments stay separate arguments, outside the script text");
    script.scriptPath = @"bin/backup.sh";
    check(!termios_run_check(script, &timeout, &error), "script: relative path");
    script.scriptPath = nil;
    check(!termios_run_check(script, &timeout, &error), "script: no path");
    script.scriptPath = @"/root/x";
    NSMutableArray *many = [NSMutableArray array];
    for (int i = 0; i <= TERMIOS_RUN_ARGUMENTS_LIMIT; i++)
        [many addObject:@"a"];
    script.arguments = many;
    check(!termios_run_check(script, &timeout, &error), "script: too many arguments");

    // The time limit: whatever the timeout and whatever came before the
    // start, the wait plus the time kept for stopping the command stays
    // within TERMIOS_RUN_TIME_LIMIT, safely under the 30 seconds of iOS.
    check(TERMIOS_RUN_TIME_LIMIT <= 20 && TERMIOS_RUN_MAX_TIMEOUT + TERMIOS_RUN_STOP_RESERVE <= TERMIOS_RUN_TIME_LIMIT,
            "deadline: the longest timeout and the stop reserve fit in the limit");
    check(TERMIOS_RUN_DEFAULT_TIMEOUT <= TERMIOS_RUN_MAX_TIMEOUT, "deadline: the default is allowed");
    check(termios_run_wait_seconds(15, 0) == 15, "deadline: the whole timeout when the start was immediate");
    check(termios_run_wait_seconds(15, 3.5) == 11.5, "deadline: a slow start (boot, busy main thread) counts");
    check(termios_run_wait_seconds(10, 12) == 0 && termios_run_wait_seconds(15, 40) == 0,
            "deadline: nothing left, stop at once");
    check(termios_run_wait_seconds(600, 0) == TERMIOS_RUN_TIME_LIMIT - TERMIOS_RUN_STOP_RESERVE,
            "deadline: a timeout over the limit is cut");
    check(termios_run_wait_seconds(NAN, 0) == TERMIOS_RUN_TIME_LIMIT - TERMIOS_RUN_STOP_RESERVE &&
            termios_run_wait_seconds(5, -3) == 5 && termios_run_wait_seconds(5, NAN) == 5,
            "deadline: odd values are bounded");
    bool bounded = true;
    for (double elapsed = 0; elapsed < 30; elapsed += 0.25) {
        for (double limit = 1; limit <= TERMIOS_RUN_MAX_TIMEOUT; limit += 1) {
            double wait = termios_run_wait_seconds(limit, elapsed);
            if (wait < 0 || (wait > 0 && elapsed + wait + TERMIOS_RUN_STOP_RESERVE > TERMIOS_RUN_TIME_LIMIT + 1e-9))
                bounded = false;
        }
    }
    check(bounded, "deadline: the action ends within the limit for every start delay and timeout");

    TermiosRunRequest *terminal = command_request(@"htop");
    terminal.action = TermiosRunActionTerminal;
    terminal.timeout = 600;
    check(termios_run_check(terminal, &timeout, &error) && timeout == 0, "terminal: no time limit");

    NSArray<NSString *> *environment = termios_run_environment(command_request(@"x"), @"/home/ann", @"ann",
            @"Europe/Berlin");
    check([environment containsObject:@"HOME=/home/ann"] && [environment containsObject:@"USER=ann"] &&
            [environment containsObject:@"LOGNAME=ann"] && [environment containsObject:@"TZ=Europe/Berlin"] &&
            [environment containsObject:@"TERM=dumb"] && [environment containsObject:@"LANG=C.UTF-8"] &&
            [environment containsObject:@"TERMIOS_SHORTCUT_ACTION=run-command"], "environment: user, zone, action");
    environment = termios_run_environment(script, @"relative", @"bad name", @"Bad Zone");
    check([environment containsObject:@"HOME=/"] && [environment containsObject:@"USER=root"] &&
            [environment indexOfObjectPassingTest:^BOOL(NSString *entry, NSUInteger i, BOOL *stop) {
                return [entry hasPrefix:@"TZ="];
            }] == NSNotFound && [environment containsObject:@"TERMIOS_SHORTCUT_ACTION=run-script"],
            "environment: unusable values are replaced or left out");
    for (NSString *entry in environment)
        check([entry rangeOfString:@"="].location != NSNotFound && [entry rangeOfString:@"\n"].location == NSNotFound,
                "environment: NAME=value on one line");

    NSData *packed = termios_run_pack(@[@"/bin/sh", @"-c", @"echo"]);
    check(packed.length == 8 + 3 + 5 + 1 && memcmp(packed.bytes, "/bin/sh\0-c\0echo\0\0", packed.length) == 0,
            "pack: NUL-terminated strings and a final NUL");
    check(termios_run_pack(@[]).length == 1, "pack: empty list");

    check(termios_run_exit_status(0) == 0 && termios_run_exit_status(3 << 8) == 3 &&
            termios_run_exit_status(255 << 8) == 255, "exit status: exit codes");
    check(termios_run_exit_status(9) == 137 && termios_run_exit_status(15) == 143, "exit status: signals");

    const char valid[] = "caf\xc3\xa9 \xe2\x82\xac";
    check([termios_run_text([NSData dataWithBytes:valid length:strlen(valid)]) isEqualToString:@"café €"],
            "text: UTF-8 kept");
    const char invalid[] = "a\xff" "b\xc3" "c\xed\xa0\x80" "d\xf4\x90\x80\x80";
    NSString *replaced = termios_run_text([NSData dataWithBytes:invalid length:strlen(invalid)]);
    check([replaced hasPrefix:@"a�b�c"] && [replaced containsString:@"d"] &&
            [replaced rangeOfString:@"�"].location != NSNotFound, "text: invalid bytes become U+FFFD");
    const char cut[] = "ok\xe2\x82";
    check([termios_run_text([NSData dataWithBytes:cut length:strlen(cut)]) isEqualToString:@"ok��"],
            "text: a character cut at the end");
    check([termios_run_text([NSData data]) isEqualToString:@""], "text: empty");

    NSError *off = termios_run_denied_error(NO), *safe = termios_run_denied_error(YES);
    check(off.code == TermiosRunErrorNotAllowed && [off.localizedDescription containsString:
            @"Allow Shortcuts to run commands"], "gate: the error names the switch");
    check(safe.code == TermiosRunErrorNotAllowed && [safe.localizedDescription containsString:@"safe mode"],
            "gate: safe mode has its own error");
    NSError *locked = termios_run_locked_error();
    check(locked.code == TermiosRunErrorNotAllowed && [locked.localizedDescription containsString:@"Unlock"] &&
            [locked.localizedDescription containsString:@"while the phone is locked"],
            "gate: a locked phone has its own error, naming the switch");
    NSError *late = termios_run_timeout_error(20, nil, nil);
    check(late.code == TermiosRunErrorTimedOut && [late.localizedDescription containsString:@"20 seconds"] &&
            [late.localizedDescription containsString:@"Open Terminal with Command"], "timeout: error says what to use");
    check(![late.localizedDescription containsString:@"before it was stopped"], "timeout: no output, no output part");
    NSMutableString *long_output = [NSMutableString string];
    for (int i = 0; i < 1000; i++)
        [long_output appendFormat:@"line %d\n", i];
    NSError *partial = termios_run_timeout_error(15, long_output, @"warning: slow\n");
    check([partial.localizedDescription containsString:@"line 999"] &&
            ![partial.localizedDescription containsString:@"line 1\n"] &&
            [partial.localizedDescription containsString:@"warning: slow"],
            "timeout: the error ends with the last output of both streams");
    check(partial.localizedDescription.length < 2 * TERMIOS_RUN_TIMEOUT_TAIL + 600, "timeout: the output part is bounded");

    // Exit detection is by process: a threaded program whose last thread is
    // not its first is reported under the process's pid. Threads made by
    // clone(CLONE_THREAD) have the creating thread as their parent, so
    // asking about the last thread itself (pid 57, parent 55, then init)
    // missed the exit of process 55, whose parent is init (1, no parent).
    check(termios_exit_report_pid(55, 1, 0) == 55, "exit: a child of init is reported by its process pid");
    check(termios_exit_report_pid(1, 0, 0) == 1, "exit: init is reported");
    check(termios_exit_report_pid(80, 55, 1) == 0, "exit: a grandchild of init is not reported");
    check(termios_exit_report_pid(0, 0, 0) == 0, "exit: no process, nothing reported");
    NSString *event = termios_run_event(TermiosRunActionCommand, 2, NO, 1.25);
    check([event isEqualToString:@"run-command exit 2 after 1.2 s"] || [event isEqualToString:@"run-command exit 2 after 1.3 s"],
            "log: action, status and duration");
    check([termios_run_event(TermiosRunActionScript, 0, YES, 20) containsString:@"timeout, stopped"] &&
            [termios_run_event(TermiosRunActionScript, -1, YES, 20) containsString:@"left running"],
            "log: timeouts");
}

static void test_output_collector(void) {
    int fds[2];
    check(pipe(fds) == 0, "collector: pipe");
    TermiosOutputCollector *collector = [[TermiosOutputCollector alloc] initWithFileDescriptor:fds[0] limit:1000];
    [collector start];
    char block[700];
    memset(block, 'x', sizeof(block));
    // More than the limit and more than a pipe buffer: the writer must never
    // block, whatever is dropped.
    for (int i = 0; i < 200; i++)
        check(write(fds[1], block, sizeof(block)) == (ssize_t) sizeof(block), "collector: writer not blocked");
    close(fds[1]);
    check([collector waitForEndOfFile:5], "collector: end of file");
    check(collector.data.length == 1000 && collector.truncated, "collector: keeps the limit, marks the rest");
    [collector stop];

    check(pipe(fds) == 0, "collector: second pipe");
    collector = [[TermiosOutputCollector alloc] initWithFileDescriptor:fds[0] limit:1000];
    [collector start];
    check(write(fds[1], "abc", 3) == 3, "collector: small write");
    // The writer keeps the pipe open, as a program left in the background
    // would: no end of file, and stop still returns.
    check(![collector waitForEndOfFile:0.3], "collector: no end of file while a writer is open");
    [collector stop];
    check([collector.data isEqualToData:[NSData dataWithBytes:"abc" length:3]] && !collector.truncated,
            "collector: what came before stop");
    check(write(fds[1], "z", 1) < 0, "collector: stop closed the read end");
    close(fds[1]);
}

// The Inbox sweep deletes only copies the app recorded, and only while each
// is the item it recorded.
static void test_inbox_sweep(void) {
    NSDate *now = [NSDate dateWithTimeIntervalSince1970:1000000];
    NSTimeInterval week = 7 * 24 * 60 * 60;
    NSDictionary *a = @{@"inode": @1, @"size": @10, @"modified": @5.5};
    NSDictionary *b = @{@"inode": @2, @"size": @20, @"modified": @6.0};
    NSDictionary *old_a = guest_inbox_record(@"a.pdf", a, [now dateByAddingTimeInterval:-week - 1]);
    NSDictionary *old_b = guest_inbox_record(@"b.pdf", b, [now dateByAddingTimeInterval:-week - 1]);
    NSDictionary *new_a = guest_inbox_record(@"c.pdf", a, [now dateByAddingTimeInterval:-60]);
    check(old_a != nil && [old_a[@"name"] isEqualToString:@"a.pdf"], "inbox: a record");
    check(guest_inbox_record(@"../x", a, now) == nil, "inbox: no record of a path outside Inbox");
    check(guest_inbox_record(@"x/y", a, now) == nil, "inbox: no record of a nested path");
    check(guest_inbox_record(@"x", @{@"inode": @1}, now) == nil, "inbox: no record without an identity");

    NSArray<NSDictionary *> *keep = nil;
    NSArray<NSString *> *expired = guest_inbox_expired(@[old_a, new_a], @{@"a.pdf": a, @"c.pdf": a}, now, week, &keep);
    check([expired isEqualToArray:@[@"a.pdf"]], "inbox: an old unchanged copy is deleted");
    check(keep.count == 1 && [keep[0][@"name"] isEqualToString:@"c.pdf"], "inbox: a recent copy is kept");

    // Unrecorded items are never in the answer, whatever is in Inbox.
    expired = guest_inbox_expired(@[], @{@"notes.txt": a, @"results": b}, now, week, &keep);
    check(expired.count == 0 && keep.count == 0, "inbox: nothing unrecorded is deleted");

    // A recorded name that now holds another item (replaced, edited, or a
    // folder of the user's) is left alone and forgotten.
    NSDictionary *changed = @{@"inode": @1, @"size": @11, @"modified": @5.5};
    expired = guest_inbox_expired(@[old_a, old_b], @{@"a.pdf": changed, @"b.pdf": a}, now, week, &keep);
    check(expired.count == 0 && keep.count == 0, "inbox: a changed or replaced item is not deleted");
    expired = guest_inbox_expired(@[old_a], @{}, now, week, &keep);
    check(expired.count == 0 && keep.count == 0, "inbox: a record of a removed item is dropped");

    // Malformed records are dropped; a newer record of a name replaces an
    // older one.
    NSArray *bad = @[@"x", @{@"name": @"../../Library", @"recorded": @0, @"inode": @1, @"size": @10, @"modified": @5.5},
            @{@"name": @"a.pdf", @"inode": @1, @"size": @10, @"modified": @5.5}];
    expired = guest_inbox_expired(bad, @{@"a.pdf": a}, now, week, &keep);
    check(expired.count == 0 && keep.count == 0, "inbox: malformed records are ignored");
    NSDictionary *again_a = guest_inbox_record(@"a.pdf", a, [now dateByAddingTimeInterval:-60]);
    expired = guest_inbox_expired(@[old_a, again_a], @{@"a.pdf": a}, now, week, &keep);
    check(expired.count == 0 && keep.count == 1, "inbox: a newer record of a name counts");
}

// termios secret set never leaves a name without a value: a failed add or
// update changes nothing, and there is no delete to fail after.
static void test_secret_store(void) {
    __block int adds = 0, updates = 0;
    __block bool stored = true; // an old value exists
    int32_t status = guest_secret_store(^int32_t { adds++; return errSecInteractionNotAllowed; },
            ^int32_t { updates++; return errSecSuccess; });
    check(status == errSecInteractionNotAllowed && adds == 1 && updates == 0 && stored,
            "secret: a failing add (locked phone) leaves the old value and stops");
    check(guest_secret_exit_status(status) == GUEST_SECRET_EXIT_UNAVAILABLE, "secret: a locked Keychain has its own status");
    adds = updates = 0;
    status = guest_secret_store(^int32_t { adds++; return errSecDuplicateItem; },
            ^int32_t { updates++; return errSecInteractionNotAllowed; });
    check(status == errSecInteractionNotAllowed && adds == 1 && updates == 1 && stored,
            "secret: an existing value is updated in place; a failing update leaves it");
    check(guest_secret_exit_status(status) == GUEST_SECRET_EXIT_UNAVAILABLE, "secret: a failing update while locked");
    status = guest_secret_store(^int32_t { return errSecDuplicateItem; }, ^int32_t { return errSecSuccess; });
    check(status == errSecSuccess && guest_secret_exit_status(status) == 0, "secret: replaced");
    adds = updates = 0;
    status = guest_secret_store(^int32_t { adds++; return errSecSuccess; }, ^int32_t { updates++; return errSecSuccess; });
    check(status == errSecSuccess && adds == 1 && updates == 0, "secret: a new name is added");
    check(guest_secret_exit_status(errSecNotAvailable) == GUEST_SECRET_EXIT_UNAVAILABLE &&
            guest_secret_exit_status(errSecUserCanceled) == 1 && guest_secret_exit_status(-34018) == 1,
            "secret: other failures are status 1");
}

// The image options of termios pick and termios convert-image, the output
// names and sizes, and the metadata a re-encoded image keeps.
static void test_image_options(void) {
    struct guest_image_options o;
    NSString *error = nil;
    const char *a[] = {"pick", "--jpeg", "-n", "3", "--max-edge", "2048", "dir", "--strip-location", NULL};
    char *args[9];
    memcpy(args, a, sizeof(a));
    int argc = guest_image_take_options(8, args, "van:T:", &o, &error);
    check(argc == 4 && !strcmp(args[1], "-n") && !strcmp(args[2], "3") && !strcmp(args[3], "dir") &&
            args[4] == NULL && o.format == GUEST_IMAGE_JPEG && o.max_edge == 2048 && o.strip_location,
            "image options: long options are taken out, the rest keep their order");
    const char *b[] = {"pick", "-T", "--png", "--max-edge=640", "--", "--jpeg", NULL};
    memcpy(args, b, sizeof(b));
    argc = guest_image_take_options(6, args, "van:T:", &o, &error);
    check(argc == 5 && !strcmp(args[1], "-T") && !strcmp(args[2], "--png") && !strcmp(args[3], "--") &&
            !strcmp(args[4], "--jpeg") && o.format == GUEST_IMAGE_KEEP && o.max_edge == 640 && !o.strip_location,
            "image options: a short option's value and everything after -- stay");
    const char *c[] = {"pick", "--jpeg", "--png", NULL};
    memcpy(args, c, sizeof(c));
    check(guest_image_take_options(3, args, "", &o, &error) == -1 && error != nil, "image options: --jpeg with --png");
    const char *bad[][3] = {{"x", "--max-edge", NULL}, {"x", "--max-edge", "abc"}, {"x", "--max-edge", "8"},
            {"x", "--max-edge", "99999"}, {"x", "--max-edge=12px", NULL}};
    bool refused = true;
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        memcpy(args, bad[i], sizeof(bad[i]));
        int n = bad[i][2] != NULL ? 3 : 2;
        error = nil;
        refused = refused && guest_image_take_options(n, args, "", &o, &error) == -1 && error != nil;
    }
    check(refused, "image options: a missing, non-numeric or out-of-range --max-edge is refused");
    const char *d[] = {"pick", "dir", NULL};
    memcpy(args, d, sizeof(d));
    check(guest_image_take_options(2, args, "", &o, &error) == 2 && !guest_image_options_active(&o),
            "image options: none given changes nothing");
    o = (struct guest_image_options) {GUEST_IMAGE_KEEP, 0, true};
    check(guest_image_options_active(&o), "image options: --strip-location alone is active");

    double w, h;
    guest_image_scaled_size(4032, 3024, 2048, &w, &h);
    check(w == 2048 && h == 1536, "image size: the longer edge is capped");
    guest_image_scaled_size(3024, 4032, 1000, &w, &h);
    check(w == 750 && h == 1000, "image size: portrait");
    guest_image_scaled_size(800, 600, 2048, &w, &h);
    check(w == 800 && h == 600, "image size: never enlarged");
    guest_image_scaled_size(10000, 1, 100, &w, &h);
    check(w == 100 && h == 1, "image size: a side never reaches zero");
    guest_image_scaled_size(640, 480, 0, &w, &h);
    check(w == 640 && h == 480, "image size: no limit");

    check(guest_image_output_name(@"IMG_0001.HEIC", GUEST_IMAGE_JPEG).length > 0 &&
            [guest_image_output_name(@"IMG_0001.HEIC", GUEST_IMAGE_JPEG) isEqualToString:@"IMG_0001.jpg"] &&
            [guest_image_output_name(@"IMG_0001.HEIC", GUEST_IMAGE_PNG) isEqualToString:@"IMG_0001.png"] &&
            [guest_image_output_name(@"IMG_0001.HEIC", GUEST_IMAGE_KEEP) isEqualToString:@"IMG_0001.HEIC"] &&
            [guest_image_output_name(@"photo", GUEST_IMAGE_JPEG) isEqualToString:@"photo.jpg"] &&
            [guest_image_output_name(@"a.b.heic", GUEST_IMAGE_JPEG) isEqualToString:@"a.b.jpg"] &&
            [guest_image_output_name(@"", GUEST_IMAGE_PNG) isEqualToString:@"image.png"],
            "image names: the original name with the new extension");
    check(guest_image_format_for_name(@"x.JPG") == GUEST_IMAGE_JPEG &&
            guest_image_format_for_name(@"x.jpeg") == GUEST_IMAGE_JPEG &&
            guest_image_format_for_name(@"x.Png") == GUEST_IMAGE_PNG &&
            guest_image_format_for_name(@"x.heic") == GUEST_IMAGE_KEEP &&
            guest_image_format_for_name(@"x") == GUEST_IMAGE_KEEP, "image names: format from the extension");
    check(guest_quicklook_as_text(@"page.html") && guest_quicklook_as_text(@"a/b.HTM") &&
            guest_quicklook_as_text(@"logo.Svg") && guest_quicklook_as_text(@"x.xhtml") &&
            guest_quicklook_as_text(@"saved.webarchive") && guest_quicklook_as_text(@"mail.mhtml") &&
            guest_quicklook_as_text(@"old.SHTM") && guest_quicklook_as_text(@"x.xhtm"),
            "quicklook: web content is shown as text");
    check(!guest_quicklook_as_text(@"photo.jpg") && !guest_quicklook_as_text(@"notes.txt") &&
            !guest_quicklook_as_text(@"report.pdf") && !guest_quicklook_as_text(@"html") &&
            !guest_quicklook_as_text(@"page.html.txt"), "quicklook: other types are shown as they are");

    NSDictionary *source = @{
        @"Orientation": @6, @"PixelWidth": @4032, @"ProfileName": @"Display P3",
        @"{Exif}": @{@"DateTimeOriginal": @"2026:01:02 03:04:05", @"FNumber": @1.8, @"MakerNote": @"x",
                @"UserComment": @"secret", @"BodySerialNumber": @"123"},
        @"{TIFF}": @{@"Make": @"Apple", @"Model": @"iPhone", @"Orientation": @6, @"Artist": @"someone"},
        @"{GPS}": @{@"Latitude": @48.1, @"Longitude": @11.5},
        @"{MakerApple}": @{@"1": @2}, @"{IPTC}": @{@"Byline": @"someone"},
    };
    NSDictionary *safe = guest_image_safe_properties(source, false);
    check(safe[@"{GPS}"] == nil && safe[@"{MakerApple}"] == nil && safe[@"{IPTC}"] == nil &&
            safe[@"PixelWidth"] == nil && safe[@"ProfileName"] == nil, "image metadata: no location, maker notes or IPTC");
    check([safe[@"Orientation"] isEqual:@1] && [safe[@"{TIFF}"][@"Orientation"] isEqual:@1],
            "image metadata: the orientation says upright");
    check([safe[@"{Exif}"][@"DateTimeOriginal"] isEqual:@"2026:01:02 03:04:05"] &&
            [safe[@"{Exif}"][@"FNumber"] isEqual:@1.8] && safe[@"{Exif}"][@"MakerNote"] == nil &&
            safe[@"{Exif}"][@"UserComment"] == nil && safe[@"{Exif}"][@"BodySerialNumber"] == nil &&
            [safe[@"{TIFF}"][@"Make"] isEqual:@"Apple"] && safe[@"{TIFF}"][@"Artist"] == nil,
            "image metadata: capture time and camera settings stay, comments, serials and names go");
    check([guest_image_safe_properties(source, true)[@"{GPS}"][@"Latitude"] isEqual:@48.1],
            "image metadata: location kept when not stripped");
    check([guest_image_safe_properties(@{@"{Exif}": @"not a dictionary"}, true)[@"Orientation"] isEqual:@1] &&
            guest_image_safe_properties(@{}, false)[@"{Exif}"] == nil, "image metadata: malformed or empty input");
}

// termios diff: bytes that are not UTF-8, the JSON in the page, and the page.
static NSString *utf8(NSData *data) {
    return data != nil ? [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] : nil;
}

// --- termios sessions and its screen (app/SessionsPure.m) ---

static NSData *bytes_of(NSString *text) {
    return [text dataUsingEncoding:NSUTF8StringEncoding];
}

static NSString *code_point_string(UTF32Char c) {
    if (c > 0xFFFF) {
        unichar pair[2];
        CFStringGetSurrogatePairForLongCharacter(c, pair);
        return [NSString stringWithCharacters:pair length:2];
    }
    unichar one = (unichar) c;
    return [NSString stringWithCharacters:&one length:1];
}

static void test_sessions_text(void) {
    check([sessions_clean_text(@"agent", 64) isEqualToString:@"agent"], "sessions: plain text is kept");
    check([sessions_clean_text(nil, 64) isEqualToString:@""] && [sessions_clean_text(@42, 64) isEqualToString:@""],
            "sessions: anything but a string is empty");
    check([sessions_clean_text(@"  padded \t", 64) isEqualToString:@"padded �"],
            "sessions: a tab is made visible and spaces trimmed");
    NSString *escape = sessions_clean_text(@"red\x1b[31mtext\x07", 64);
    check([escape isEqualToString:@"red�[31mtext�"], "sessions: terminal escapes cannot reach the screen");
    // Every bidirectional control, isolate and mark becomes visible.
    UTF32Char hidden[] = {0x202A, 0x202B, 0x202C, 0x202D, 0x202E, 0x2066, 0x2067, 0x2068, 0x2069, 0x200E, 0x200F,
            0x061C, 0x200B, 0x2060, 0xFEFF, 0x00AD, 0x2028, 0x2029, 0x0085, 0xE0041, 0x0000};
    bool all = true;
    for (size_t i = 0; i < sizeof(hidden) / sizeof(hidden[0]); i++) {
        NSString *text = [NSString stringWithFormat:@"a%@b", code_point_string(hidden[i])];
        NSString *clean = sessions_clean_text(text, 64);
        if (![clean isEqualToString:@"a�b"] || !sessions_text_has_hidden(text)) {
            printf("  not replaced: U+%04X\n", (unsigned) hidden[i]);
            all = false;
        }
    }
    check(all, "sessions: bidirectional controls, zero-width characters and separators become U+FFFD");
    // A right-to-left override cannot make "stop" read as something else.
    NSString *spoof = [NSString stringWithFormat:@"%@pots", code_point_string(0x202E)];
    check([sessions_clean_text(spoof, 64) isEqualToString:@"�pots"], "sessions: an override is shown, not obeyed");
    check(!sessions_text_has_hidden(@"Ünïcödé 日本語 עברית"), "sessions: ordinary letters of any script are kept");
    NSString *family = [NSString stringWithFormat:@"\U0001F469%C\U0001F4BB", (unichar) 0x200D];
    check([sessions_clean_text(family, 64) isEqualToString:family], "sessions: a joiner inside an emoji sequence stays");
    check([sessions_clean_text([NSString stringWithFormat:@"a%Cb", (unichar) 0x200D], 64) isEqualToString:@"a�b"], "sessions: a joiner between letters is shown");
    check([sessions_clean_text(@"abcdefghij", 5) isEqualToString:@"abcd…"], "sessions: long text is cut with an ellipsis");
    check([sessions_clean_path(@"/root/projects/termios", 10) isEqualToString:@"…s/termios"],
            "sessions: a long path keeps its end");
    NSString *flags = @"\U0001F1EB\U0001F1F7\U0001F1E9\U0001F1EA\U0001F1EE\U0001F1F9";
    NSString *cut = sessions_clean_text(flags, 2);
    check([cut isEqualToString:@"\U0001F1EB\U0001F1F7…"], "sessions: cutting never splits a composed character");
    NSMutableString *huge = [NSMutableString string];
    for (int i = 0; i < 100000; i++)
        [huge appendString:@"x"];
    check(sessions_clean_text(huge, 80).length == 80, "sessions: a huge text is cut to its limit");
    NSString *isolated = sessions_isolate(@"abc");
    check(isolated.length == 5 && [isolated characterAtIndex:0] == 0x2068 && [isolated characterAtIndex:4] == 0x2069,
            "sessions: guest text in a sentence is isolated");
}

static void test_sessions_names(void) {
    check(sessions_valid_keep_name(@"agent") && sessions_valid_keep_name(@"my-agent_2"), "sessions: keep names");
    bool none = true;
    for (NSString *name in @[@"", @"-x", @"_x", @"a b", @"a;b", @"a'b", @"a\nb", @"a/b", @"$(x)", @"a.b",
            [@"" stringByPaddingToLength:65 withString:@"a" startingAtIndex:0], @"ägent"])
        none = none && !sessions_valid_keep_name(name);
    check(none && !sessions_valid_keep_name(@3), "sessions: a keep name that could reach a shell is refused");
    check(sessions_valid_job_id(@"app-20261205T031500Z-0a1b2c3d") && sessions_valid_job_id(@"nightly.20261205T000000Z"),
            "sessions: job IDs");
    check(!sessions_valid_job_id(@".hidden") && !sessions_valid_job_id(@"a b") && !sessions_valid_job_id(@"a/b") &&
            !sessions_valid_job_id(@"-x") && !sessions_valid_job_id(nil), "sessions: other job IDs are refused");
}

static void test_sessions_sources(void) {
    NSString *problem = nil;
    NSData *input = bytes_of(@"termios-sessions-sources/1\nkeep 0 19 13\n[{\"name\":\"agent\"}]\nkeep warning\n"
            "jobs timeout 0 0\n");
    NSDictionary *sources = sessions_parse_sources(input, &problem);
    check(sources != nil && [sources[@"keep"][@"status"] isEqual:@"0"] &&
            [sources[@"keep"][@"output"] isEqual:bytes_of(@"[{\"name\":\"agent\"}]\n")] &&
            [sources[@"keep"][@"error"] isEqual:bytes_of(@"keep warning\n")] &&
            [sources[@"jobs"][@"status"] isEqual:@"timeout"], "sessions: sources are read from their frames");
    check(sessions_parse_sources(bytes_of(@"termios-sessions-sources/1\n"), &problem).count == 0,
            "sessions: no sources at all is fine");
    NSArray *broken = @[@"", @"other/1\n", @"termios-sessions-sources/1\nkeep 0 50 0\n[]",
            @"termios-sessions-sources/1\nkeep 0 2 0\n[]keep 0 2 0\n[]", @"termios-sessions-sources/1\nkeep x 2 0\n[]",
            @"termios-sessions-sources/1\nKEEP 0 2 0\n[]", @"termios-sessions-sources/1\nkeep 0 -2 0\n[]",
            @"termios-sessions-sources/1\nkeep 0 2\n[]", @"termios-sessions-sources/1\nkeep 0 99999999 0\n",
            @"termios-sessions-sources/1\nkeep 0 2 0"];
    bool refused = true;
    for (NSString *text in broken) {
        problem = nil;
        if (sessions_parse_sources(bytes_of(text), &problem) != nil || problem.length == 0) {
            printf("  accepted: %s\n", text.UTF8String);
            refused = false;
        }
    }
    check(refused, "sessions: broken framing is refused with a reason");
}

static NSDictionary *source_frame(NSString *status, NSString *output, NSString *error) {
    return @{@"status": status, @"output": bytes_of(output), @"error": bytes_of(error)};
}

static void test_sessions_rows(void) {
    NSString *problem = nil;
    NSString *keep = @"[\n{\"name\":\"agent\",\"state\":\"alive\",\"warm\":true,\"attached\":false,\"readable\":true,"
            "\"last_seen\":1764537600,\"last_output\":1764537700,\"directory\":\"/root/p\\u202eq\","
            "\"command\":\"'my-agent'\",\"resume\":\"my-agent --continue\"},\n"
            "{\"name\":\"rm -rf /\",\"state\":\"alive\"},\n"
            "{\"name\":\"other\",\"state\":\"exploded\",\"warm\":\"yes\",\"last_seen\":-5,\"directory\":7},\n"
            "\"not an object\"\n]";
    NSArray *rows = sessions_kept_rows(bytes_of(keep), &problem);
    check(rows.count == 2, "sessions: kept rows with a bad name are left out");
    NSDictionary *agent = rows.firstObject;
    check([agent[@"name"] isEqual:@"agent"] && [agent[@"state"] isEqual:@"alive"] && [agent[@"warm"] boolValue] &&
            [agent[@"attached"] isEqual:@NO] && [agent[@"last_output"] isEqual:@1764537700] &&
            [agent[@"directory"] isEqual:@"/root/p�q"] && [agent[@"resume"] isEqual:@"my-agent --continue"],
            "sessions: a kept row is read and cleaned");
    NSDictionary *other = rows.lastObject;
    check([other[@"state"] isEqual:@"unknown"] && [other[@"warm"] isEqual:@NO] && other[@"last_seen"] == nil &&
            [other[@"directory"] isEqual:@""], "sessions: wrong types in a kept row become safe values");
    check(agent[@"waiting"] == nil && agent[@"waiting_text"] == nil, "sessions: no waiting mark without one");
    NSArray *marked = sessions_kept_rows(bytes_of(@"[{\"name\":\"a\",\"state\":\"alive\",\"waiting\":true,"
            "\"waiting_text\":\"Apply\\u0007 it?\\u202e\",\"waiting_since\":1764537800},"
            "{\"name\":\"b\",\"state\":\"stopped\",\"waiting\":true,\"waiting_text\":\"old\"},"
            "{\"name\":\"c\",\"state\":\"alive\",\"waiting\":\"yes\",\"waiting_text\":\"x\"},"
            "{\"name\":\"d\",\"state\":\"alive\",\"waiting\":true,\"waiting_text\":7}]"), &problem);
    check(marked.count == 4 && [marked[0][@"waiting"] isEqual:@YES] &&
            [marked[0][@"waiting_text"] isEqual:sessions_clean_text(@"Apply\a it?\u202e", SESSIONS_WAITING_CHARS)] &&
            ![marked[0][@"waiting_text"] containsString:@"\a"] && [marked[0][@"waiting_since"] isEqual:@1764537800],
            "sessions: a waiting mark is read and its text cleaned");
    check(marked[1][@"waiting"] == nil && marked[2][@"waiting"] == nil,
            "sessions: a waiting mark counts only for a running program and as a boolean");
    check([marked[3][@"waiting"] isEqual:@YES] && [marked[3][@"waiting_text"] isEqual:@""],
            "sessions: a waiting text that is not text is empty");
    NSString *table = sessions_table(@{@"sources": @{@"keep": @{@"state": @"ok"}}, @"kept": marked});
    check([table containsString:@"waiting for you: Apply"], "sessions: the table shows the waiting mark");
    check(sessions_kept_rows(bytes_of(@"{\"name\":\"x\"}"), &problem) == nil && problem.length > 0,
            "sessions: a kept list that is not an array is refused");
    check(sessions_kept_rows(bytes_of(@"nonsense"), &problem) == nil, "sessions: output that is not JSON is refused");
    NSMutableString *deep = [NSMutableString string];
    for (int i = 0; i < 5000; i++)
        [deep appendString:@"["];
    check(sessions_kept_rows(bytes_of(deep), &problem) == nil, "sessions: deep nesting is refused before parsing");
    NSMutableData *invalid = [bytes_of(@"[{\"name\":\"x\",\"state\":\"alive\",\"directory\":\"/a") mutableCopy];
    [invalid appendBytes:"\xff\xfe" length:2];
    [invalid appendData:bytes_of(@"b\"}]")];
    rows = sessions_kept_rows(invalid, &problem);
    check(rows.count == 1 && [rows[0][@"directory"] isEqual:@"/a��b"],
            "sessions: invalid UTF-8 in a directory is replaced, not fatal");
    // Bytes some decoders let through (an encoded surrogate, an overlong
    // form, a code point past U+10FFFF), and the escape of a lone surrogate
    // that Python writes for such a name: each one is replaced, and the
    // other rows are still read.
    invalid = [bytes_of(@"[{\"name\":\"a\",\"directory\":\"/x") mutableCopy];
    [invalid appendBytes:"\xed\xa0\x80" "\xc0\xaf" "\xf4\x90\x80\x80" length:9];
    [invalid appendData:bytes_of(@"\"},{\"name\":\"b\",\"directory\":\"/y\\udcff\\ud83d\\ude00\"},"
            "{\"name\":\"c\",\"command\":\"\\\\udcff\"}]")];
    rows = sessions_kept_rows(invalid, &problem);
    check(rows.count == 3 && [rows[0][@"directory"] hasPrefix:@"/x�"] && ![rows[0][@"directory"] containsString:@"\\"] &&
            [rows[1][@"directory"] isEqual:@"/y�\U0001F600"] && [rows[2][@"command"] isEqual:@"\\udcff"],
            "sessions: undecodable bytes and lone surrogate escapes are replaced, not fatal to the list");
    NSString *jobs = @"[{\"id\":\"app-1\",\"state\":\"running\",\"label\":\"nightly\\u001b[2J build\","
            "\"command\":\"template nightly\",\"started\":\"2026-12-05T03:15:00Z\",\"cancel_requested\":false},"
            "{\"id\":\"../escape\",\"state\":\"queued\"}]";
    rows = sessions_job_rows(bytes_of(jobs), &problem);
    check(rows.count == 1 && [rows[0][@"label"] isEqual:@"nightly�[2J build"] &&
            [rows[0][@"started"] isEqual:@"2026-12-05T03:15:00Z"], "sessions: job rows are read, checked and cleaned");
    NSArray *busy = sessions_busy_rows(@[@{@"id": @3, @"label": @"make", @"seconds": @12, @"pid": @40},
            @{@"label": @"no id"}, @"junk"]);
    check(busy.count == 1 && [busy[0][@"seconds"] isEqual:@12], "sessions: busy rows are checked");
    NSArray *sessions = sessions_session_rows(@[@{@"id": @1, @"title": @"vim\x1b]0;evil\x07", @"program": @"vim",
            @"directory": @"/root", @"idle_seconds": @3.7, @"state": @"running", @"active": @YES}]);
    check(sessions.count == 1 && [sessions[0][@"title"] isEqual:@"vim�]0;evil�"] &&
            [sessions[0][@"idle_seconds"] isEqual:@3], "sessions: session rows are cleaned");

    NSArray<NSDictionary *> *out = nil;
    NSDictionary *state = sessions_source_result(@"keep", source_frame(@"timeout", @"", @""), &out);
    check([state[@"state"] isEqual:@"timeout"] && out.count == 0, "sessions: a source that timed out says so");
    state = sessions_source_result(@"keep", source_frame(@"127", @"", @"sh: termios-keep: not found\n"), &out);
    check([state[@"state"] isEqual:@"missing"] && [state[@"detail"] isEqual:@"sh: termios-keep: not found"],
            "sessions: a missing source names the problem");
    state = sessions_source_result(@"jobs", source_frame(@"3", @"", @"warning\ntermios job: no spool\n\n"), &out);
    check([state[@"state"] isEqual:@"failed"] && [state[@"detail"] isEqual:@"termios job: no spool"],
            "sessions: a failing source gives its last message");
    state = sessions_source_result(@"jobs", source_frame(@"0", @"garbage", @""), &out);
    check([state[@"state"] isEqual:@"invalid"], "sessions: a source with bad output is invalid");
    state = sessions_source_result(@"jobs", nil, &out);
    check([state[@"state"] isEqual:@"absent"], "sessions: a source not asked is absent");
}

static void test_sessions_report(void) {
    NSDictionary *sources = @{
        @"keep": source_frame(@"0", @"[{\"name\":\"agent\",\"state\":\"alive\",\"attached\":true,\"last_output\":1000,"
                "\"directory\":\"/root/p\",\"command\":\"'a'\"}]", @""),
        @"jobs": source_frame(@"timeout", @"", @""),
    };
    NSDictionary *report = sessions_report(@[@{@"id": @2, @"title": @"Shell 2", @"program": @"ash",
            @"directory": @"/root", @"idle_seconds": @75}], @[@{@"id": @1, @"label": @"make", @"seconds": @30}],
            sources, 1060.4);
    check([report[@"format"] isEqual:@"termios-sessions/1"] && [report[@"time"] isEqual:@1060] &&
            [report[@"kept"] count] == 1 && [report[@"jobs"] count] == 0 &&
            [report[@"sources"][@"jobs"][@"state"] isEqual:@"timeout"], "sessions: the report");
    check([NSJSONSerialization isValidJSONObject:report], "sessions: the report is valid JSON");
    NSData *json = [NSJSONSerialization dataWithJSONObject:report options:0 error:nil];
    NSString *problem = nil;
    NSDictionary *back = sessions_parse_report(json, &problem);
    check([back isEqual:report], "sessions: a report reads back the same");
    NSMutableDictionary *forged = [report mutableCopy];
    forged[@"kept"] = @[@{@"name": @"x; rm -rf /", @"state": @"alive"}, @{@"name": @"ok", @"state": @"alive",
            @"directory": [@"/" stringByAppendingString:code_point_string(0x202E)]}];
    back = sessions_parse_report([NSJSONSerialization dataWithJSONObject:forged options:0 error:nil], &problem);
    check([back[@"kept"] count] == 1 && [back[@"kept"][0][@"directory"] isEqual:@"/�"],
            "sessions: a forged report is checked again");
    check(sessions_parse_report(bytes_of(@"{\"format\":\"other\"}"), &problem) == nil,
            "sessions: another format is refused");
    NSString *table = sessions_table(report);
    check([table containsString:@"SESSIONS"] && [table containsString:@"Shell 2"] && [table containsString:@"1 min"] &&
            [table containsString:@"agent"] && [table containsString:@"yes"] &&
            [table containsString:@"termios-job did not answer in time"] && [table containsString:@"make"],
            "sessions: the table");
    check(![table containsString:@"\x1b"], "sessions: the table has no escapes");
    check([table containsString:@"\n  agent "] && [table containsString:@"\n  2   Shell 2"],
            "sessions: table rows are indented under their heading");
    check([sessions_age_text(3) isEqual:@"now"] && [sessions_age_text(42) isEqual:@"42 s"] &&
            [sessions_age_text(300) isEqual:@"5 min"] && [sessions_age_text(7200) isEqual:@"2 h"] &&
            [sessions_age_text(3 * 86400) isEqual:@"3 d"] && [sessions_age_text(-1) isEqual:@"-"], "sessions: ages");
}

static void test_sessions_lines(void) {
    NSArray *lines = sessions_last_lines(@"one\n\x1b[32mtwo\x1b[0m\r\nthree\tfour\nprogress 10%\rprogress 100%\n\n\n",
            3, 200);
    check([lines isEqual:@[@"two", @"three    four", @"progress 100%"]],
            "sessions: last output lines without colours, tabs or redrawn parts");
    check([sessions_last_lines(@"a\nb\nc", 10, 200) isEqual:@[@"a", @"b", @"c"]], "sessions: fewer lines than asked");
    check([sessions_last_lines(@"\x1b]0;title\x07shown", 1, 200) isEqual:@[@"shown"]],
            "sessions: a title sequence is removed");
    check([sessions_last_lines(@"abcdef", 1, 4)[0] isEqual:@"abc…"], "sessions: long lines are cut");
}

static void test_diff_page(void) {
    // e2 82 is one maximal subpart (one U+FFFD); ed a0 80 is three (ed cannot
    // start a surrogate); f0 9f 99 82 is a valid emoji.
    const unsigned char mixed[] = {'a', 0xff, 'b', 0xc3, 0xa9, 0xe2, 0x82, 'c', 0xed, 0xa0, 0x80, 0xf0, 0x9f, 0x99, 0x82,
            0xf0, 0x9f, 0x99};
    NSString *text = guest_utf8_lossy([NSData dataWithBytes:mixed length:sizeof(mixed)]);
    check([text isEqualToString:@"a\uFFFDb\u00E9\uFFFDc\uFFFD\uFFFD\uFFFD\U0001F642\uFFFD"],
            "diff: each maximal invalid UTF-8 subpart becomes one U+FFFD, valid characters stay");
    check([guest_utf8_lossy([@"plain" dataUsingEncoding:NSUTF8StringEncoding]) isEqualToString:@"plain"] &&
            [guest_utf8_lossy([NSData data]) isEqualToString:@""], "diff: valid UTF-8 and empty input");
    const unichar separators[] = {0x2028, 0x2029};
    NSString *hostile = [NSString stringWithFormat:@"</script><script>alert(1)</script><!-- & %@",
            [NSString stringWithCharacters:separators length:2]];
    NSString *json = utf8(guest_json_for_html(@{@"diff": hostile}));
    check(json != nil && [json rangeOfString:@"<"].location == NSNotFound && [json rangeOfString:@">"].location == NSNotFound &&
            [json rangeOfString:@"&"].location == NSNotFound &&
            [json rangeOfCharacterFromSet:[NSCharacterSet characterSetWithRange:NSMakeRange(0x2028, 2)]].location == NSNotFound,
            "diff: no markup characters or line separators in the JSON");
    NSDictionary *back = json != nil ? [NSJSONSerialization JSONObjectWithData:[json dataUsingEncoding:NSUTF8StringEncoding]
            options:0 error:nil] : nil;
    check([back[@"diff"] isEqualToString:hostile], "diff: the escaped JSON reads back the same");
    check(guest_json_for_html(@{@"x": [NSDate date]}) == nil, "diff: what JSON cannot hold is refused");

    NSString *nonce = @"QUJDREVGR0hJSktMTU5PUA==";
    NSDictionary *theme = @{@"dark": @YES, @"red": @"#cc6352"};
    NSString *page = utf8(guest_diff_page(@"var x = 1;", hostile, true, theme, nonce));
    // The page is tests/terminal/diff_page_template.html filled in, the
    // template the browser test loads.
    NSString *template = [NSString stringWithContentsOfFile:@"tests/terminal/diff_page_template.html"
                                                   encoding:NSUTF8StringEncoding error:nil];
    NSString *data = utf8(guest_json_for_html(@{@"diff": hostile, @"truncated": @YES, @"theme": theme}));
    NSString *expected = [[[template stringByReplacingOccurrencesOfString:@"{{NONCE}}" withString:nonce]
            stringByReplacingOccurrencesOfString:@"{{DATA}}" withString:data ?: @""]
            stringByReplacingOccurrencesOfString:@"{{SCRIPT}}" withString:@"var x = 1;"];
    check(template != nil && page != nil && [page isEqualToString:expected],
            "diff: the page is the shared template filled in (run from the repository root)");
    check([page containsString:@"default-src 'none'"] && [page containsString:@"\"truncated\":true"],
            "diff: the page carries the policy and the data");
    NSRange start = [page rangeOfString:@"id=\"termios-diff-data\">"];
    NSRange end = start.location != NSNotFound ? [page rangeOfString:@"</script>" options:0
            range:NSMakeRange(NSMaxRange(start), page.length - NSMaxRange(start))] : NSMakeRange(NSNotFound, 0);
    NSString *block = end.location != NSNotFound ? [page substringWithRange:NSMakeRange(NSMaxRange(start),
            end.location - NSMaxRange(start))] : @"<";
    check([block rangeOfString:@"<"].location == NSNotFound && [block containsString:@"alert(1)"],
            "diff: the data block holds the whole diff and ends where the page ends it");
    check(guest_diff_page(@"x = '</SCRIPT>'", @"", false, nil, nonce) == nil &&
            guest_diff_page(@"x = '<!--'", @"", false, nil, nonce) == nil,
            "diff: a script that could end its element is refused");
    check(guest_diff_page(@"x", @"", false, nil, @"short") == nil &&
            guest_diff_page(@"x", @"", false, nil, @"QUJDREVGR0hJSktMTU5P\"><x") == nil,
            "diff: a nonce must be long base64 text");
    // 4 MiB of '<' is the worst case for escaping: six bytes each.
    NSString *worst = [@"" stringByPaddingToLength:(4 << 20) withString:@"<" startingAtIndex:0];
    NSData *big = guest_diff_page(@"x", worst, false, nil, nonce);
    check(big != nil && big.length < (size_t) 6 * (4 << 20) + 4096, "diff: the largest page stays within six times its input");
}

// The line for an image slot: first come, first served, bounded, and a
// waiter that gives up does not block the ones behind it.
static void test_image_queue(void) {
    struct guest_image_queue q = {0};
    unsigned long a = 0, b = 0, c = 0, d = 0;
    check(guest_image_queue_join(&q, 3, &a) && guest_image_queue_join(&q, 3, &b) && guest_image_queue_join(&q, 3, &c),
            "image queue: three join");
    check(!guest_image_queue_join(&q, 3, &d), "image queue: a fourth waiter is refused");
    check(!guest_image_queue_take(&q, b) && guest_image_queue_take(&q, a), "image queue: the first in line goes first");
    check(!guest_image_queue_take(&q, b), "image queue: one holder at a time");
    check(guest_image_queue_join(&q, 3, &d), "image queue: taking the slot leaves room in line");
    guest_image_queue_leave(&q, b);
    guest_image_queue_release(&q);
    check(!guest_image_queue_take(&q, d) && guest_image_queue_take(&q, c),
            "image queue: a waiter that left is skipped, order is kept");
    guest_image_queue_release(&q);
    check(guest_image_queue_take(&q, d) && q.count == 0, "image queue: the last one");
    guest_image_queue_release(&q);
    struct guest_image_queue big = {0};
    int joined = 0;
    for (int i = 0; i < 100; i++)
        joined += guest_image_queue_join(&big, 1000, &a);
    check(joined == GUEST_IMAGE_QUEUE_MAX, "image queue: never more than GUEST_IMAGE_QUEUE_MAX waiters");
}

// termios diff reads its input with a stall limit: end of file, a cut at the
// limit, nothing arriving, and cancellation.
static void test_read_stream(void) {
    int p[2];
    enum guest_read_end end;
    pipe(p);
    write(p[1], "hello\n", 6);
    close(p[1]);
    NSData *data = guest_read_stream(p[0], 100, 2, nil, &end);
    check(end == GUEST_READ_EOF && data.length == 6, "read stream: to the end");
    close(p[0]);
    pipe(p);
    write(p[1], "0123456789", 10);
    close(p[1]);
    data = guest_read_stream(p[0], 4, 2, nil, &end);
    check(end == GUEST_READ_TRUNCATED && data.length == 4, "read stream: cut at the limit");
    close(p[0]);
    pipe(p);
    write(p[1], "partial", 7);
    NSDate *start = [NSDate date];
    data = guest_read_stream(p[0], 100, 2, nil, &end);
    double waited = -start.timeIntervalSinceNow;
    check(end == GUEST_READ_STALLED && data.length == 7 && waited >= 1.5 && waited < 5,
            "read stream: a writer that stops sending gives up after the stall limit");
    __block int asked = 0;
    data = guest_read_stream(p[0], 100, 30, ^bool { return ++asked >= 2; }, &end);
    check(end == GUEST_READ_CANCELLED && asked == 2, "read stream: cancellation is asked once a second");
    close(p[0]);
    close(p[1]);
}

// Everything a pipe's reader can take now, without waiting.
static NSData *drain(int fd) {
    NSMutableData *data = [NSMutableData data];
    int flags = fcntl(fd, F_GETFL);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    char buffer[4096];
    ssize_t n;
    while ((n = read(fd, buffer, sizeof(buffer))) > 0)
        [data appendBytes:buffer length:(size_t) n];
    fcntl(fd, F_SETFL, flags);
    return data;
}

// Fills a pipe through its (blocking) write end until it takes nothing more;
// returns the number of bytes written.
static size_t fill(int fd) {
    int flags = fcntl(fd, F_GETFL);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    char buffer[1024];
    memset(buffer, 'x', sizeof(buffer));
    size_t total = 0;
    for (size_t size = sizeof(buffer); size > 0; size /= 2) {
        ssize_t n;
        while ((n = write(fd, buffer, size)) > 0)
            total += (size_t) n;
    }
    fcntl(fd, F_SETFL, flags);
    return total;
}

static NSData *text_data(NSString *text) {
    return [text dataUsingEncoding:NSUTF8StringEncoding];
}

static void test_pending_output(void) {
    int p[2];
    pipe(p);
    size_t filler = fill(p[1]);
    GuestPendingOutput *output = [[GuestPendingOutput alloc] initWithLimit:8];
    NSUInteger dropped = 0;
    for (int i = 0; i < 20; i++)
        dropped += [output add:text_data([NSString stringWithFormat:@"line %d\n", i])];
    check(dropped == 12 && output.dropped == 12 && output.count == 8, "pending output: at most the limit waits");
    NSDate *start = [NSDate date];
    bool ok = [output flushNow:p[1]];
    check(ok && -start.timeIntervalSinceNow < 1 && output.count == 8,
            "pending output: a full pipe is not waited for");
    drain(p[0]);
    ok = [output flushNow:p[1]];
    NSString *text = [[NSString alloc] initWithData:drain(p[0]) encoding:NSUTF8StringEncoding];
    check(ok && output.count == 0 && [text isEqualToString:@"line 12\nline 13\nline 14\nline 15\nline 16\n"
            "line 17\nline 18\nline 19\n"], "pending output: the newest lines, whole, once the reader reads");

    // A long line begun before the pipe filled is finished, never dropped
    // or cut, however many lines arrive after it.
    fill(p[1]);
    char some[600];
    ssize_t taken = read(p[0], some, sizeof(some));
    NSMutableString *long_line = [NSMutableString string];
    for (int i = 0; i < 2000; i++)
        [long_line appendString:@"b"];
    [long_line appendString:@"\n"];
    output = [[GuestPendingOutput alloc] initWithLimit:4];
    [output add:text_data(long_line)];
    [output flushNow:p[1]];
    NSMutableData *all = [NSMutableData dataWithData:drain(p[0])];
    bool begun = [[[NSString alloc] initWithData:all encoding:NSUTF8StringEncoding] containsString:@"b"];
    for (int i = 0; i < 10; i++)
        [output add:text_data([NSString stringWithFormat:@"n%d\n", i])];
    for (int i = 0; i < 100 && output.count > 0; i++) {
        [output flushNow:p[1]];
        [all appendData:drain(p[0])];
    }
    text = [[NSString alloc] initWithData:all encoding:NSUTF8StringEncoding];
    NSRange first = [text rangeOfString:@"b"];
    NSString *after = first.location != NSNotFound ? [text substringFromIndex:first.location] : @"";
    check(taken == 600 && filler > 0 && begun && output.count == 0 && output.dropped == 7 &&
            [after isEqualToString:[long_line stringByAppendingString:@"n7\nn8\nn9\n"]],
            "pending output: a line begun is finished, then the newest");

    // flushAll waits for the reader and writes everything, in order.
    output = [[GuestPendingOutput alloc] initWithLimit:4];
    [output add:text_data(@"one\n")];
    [output add:text_data(@"two\n")];
    ok = [output flushAll:p[1] cancelled:nil];
    text = [[NSString alloc] initWithData:drain(p[0]) encoding:NSUTF8StringEncoding];
    check(ok && output.count == 0 && [text isEqualToString:@"one\ntwo\n"], "pending output: flushAll writes it all");

    // A reader that stopped reading: the wait for room ends soon after the
    // command is cancelled, although no write is ever interrupted.
    fill(p[1]);
    __block int asked = 0;
    start = [NSDate date];
    ok = guest_write_cancellable(p[1], "stuck\n", 6, ^bool { return ++asked >= 3; });
    double waited = -start.timeIntervalSinceNow;
    check(!ok && asked == 3 && waited >= 0.15 && waited < 2,
            "cancellable write: a full pipe is left once cancelled, between slices");
    output = [[GuestPendingOutput alloc] initWithLimit:4];
    [output add:text_data(@"five\n")];
    asked = 0;
    start = [NSDate date];
    ok = [output flushAll:p[1] cancelled:^bool { return ++asked >= 2; }];
    check(!ok && asked == 2 && -start.timeIntervalSinceNow < 2, "pending output: flushAll stops once cancelled");
    drain(p[0]);
    NSMutableData *big = [NSMutableData dataWithLength:3000];
    memset(big.mutableBytes, 'z', big.length);
    __block NSMutableData *got = [NSMutableData data];
    dispatch_semaphore_t read_all = dispatch_semaphore_create(0);
    int reader = p[0];
    [NSThread detachNewThreadWithBlock:^{
        char buffer[700];
        ssize_t n;
        while (got.length < 3000 && (n = read(reader, buffer, sizeof(buffer))) > 0)
            [got appendBytes:buffer length:(size_t) n];
        dispatch_semaphore_signal(read_all);
    }];
    ok = guest_write_cancellable(p[1], big.bytes, big.length, nil);
    dispatch_semaphore_wait(read_all, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
    check(ok && [got isEqualToData:big], "cancellable write: everything arrives, in order");

    // A reply is written also once the command is cancelled, while the
    // reader takes it; a reader that stopped reading holds it only until
    // the command is cancelled.
    ok = guest_write_reply(p[1], "last\n", 5, ^bool { return true; });
    text = [[NSString alloc] initWithData:drain(p[0]) encoding:NSUTF8StringEncoding];
    check(ok && [text isEqualToString:@"last\n"], "reply: written once cancelled while the reader takes it");
    NSMutableData *reply = [NSMutableData dataWithLength:5000];
    memset(reply.mutableBytes, 'r', reply.length);
    fill(p[1]);
    asked = 0;
    start = [NSDate date];
    ok = guest_write_reply(p[1], reply.bytes, reply.length, ^bool { return ++asked >= 3; });
    waited = -start.timeIntervalSinceNow;
    check(!ok && asked == 3 && waited >= 0.15 && waited < 2, "reply: a full pipe is left once cancelled");
    drain(p[0]);
    asked = 0;
    ok = guest_write_reply(p[1], reply.bytes, reply.length, ^bool { asked++; return false; });
    NSData *whole = drain(p[0]);
    check(ok && [whole isEqualToData:reply], "reply: everything arrives while the reader reads");
    output = [[GuestPendingOutput alloc] initWithLimit:4];
    [output add:text_data(@"six\n")];
    ok = [output flushAll:p[1] cancelled:guest_reply_cancelled(p[1], ^bool { return true; })];
    text = [[NSString alloc] initWithData:drain(p[0]) encoding:NSUTF8StringEncoding];
    check(ok && [text isEqualToString:@"six\n"], "pending output: the last lines of a command still arrive");
    output = [[GuestPendingOutput alloc] initWithLimit:4];
    close(p[0]);

    // With the reader gone, flushing fails at once, and what is added later
    // is discarded.
    [output add:text_data(@"three\n")];
    ok = [output flushNow:p[1]];
    [output add:text_data(@"four\n")];
    check(!ok && output.count == 0 && ![output flushAll:p[1] cancelled:nil], "pending output: a reader that is gone ends it");
    close(p[1]);
}

static bool uuid_is(const char *text, size_t length, const uint8_t *want) {
    uint8_t out[16];
    size_t got = guest_ble_parse_uuid(text, out);
    return got == length && (length == 0 || memcmp(out, want, length) == 0);
}

static NSString *string_of(NSData *data) {
    return [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
}

static void test_ble(void) {
    static const uint8_t heart[] = {0x18, 0x0d};
    static const uint8_t nus[] = {0x6e, 0x40, 0x00, 0x01, 0xb5, 0xa3, 0xf3, 0x93, 0xe0, 0xa9, 0xe5, 0x0e, 0x24, 0xdc,
            0xca, 0x9e};
    static const uint8_t thirty_two[] = {0x12, 0x34, 0x56, 0x78, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0x80, 0x5f,
            0x9b, 0x34, 0xfb};
    check(uuid_is("180d", 2, heart) && uuid_is("180D", 2, heart), "ble: a 16-bit UUID in either case");
    check(uuid_is("0000180D-0000-1000-8000-00805F9B34FB", 2, heart) &&
            uuid_is("0000180d-0000-1000-8000-00805f9b34fb", 2, heart),
            "ble: a UUID on the Bluetooth Base UUID is the 16-bit one");
    check(uuid_is("6E400001-B5A3-F393-E0A9-E50E24DCCA9E", 16, nus) &&
            uuid_is("6e400001-b5a3-f393-e0a9-e50e24dcca9e", 16, nus), "ble: a 128-bit UUID in either case");
    check(uuid_is("12345678-0000-1000-8000-00805F9B34FB", 16, thirty_two), "ble: a 32-bit UUID stays in full");
    const char *bad[] = {"", "180", "180dd", "18 d", "180g", "0x180d", " 180d", "180d ",
            "6E400001B5A3F393E0A9E50E24DCCA9E", "6E400001-B5A3-F393-E0A9-E50E24DCCA9",
            "6E400001-B5A3-F393-E0A9-E50E24DCCA9EF", "6E40000-1B5A3-F393-E0A9-E50E24DCCA9E",
            "{6E400001-B5A3-F393-E0A9-E50E24DCCA9}", "6E400001-B5A3-F393-E0A9+E50E24DCCA9E",
            "6E400001-B5A3-F393-E0A9-E50E24DCCA9G", "12345678"};
    bool refused = true;
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        refused = refused && uuid_is(bad[i], 0, NULL);
    uint8_t out[16];
    refused = refused && guest_ble_parse_uuid(NULL, out) == 0;
    check(refused, "ble: anything else is not a UUID");
    check(guest_ble_parse_identifier("6E400001-B5A3-F393-E0A9-E50E24DCCA9E", out) && memcmp(out, nus, 16) == 0 &&
            guest_ble_parse_identifier("0000180D-0000-1000-8000-00805F9B34FB", out) && out[2] == 0x18 &&
            !guest_ble_parse_identifier("180D", out) && !guest_ble_parse_identifier("6E400001B5A3F393E0A9E50E24DCCA9E", out),
            "ble: identifiers are the 36-character form, never shortened");
    static const uint8_t short_32[] = {0x00, 0x00, 0x2a, 0x37}, long_32[] = {0x12, 0x34, 0x56, 0x78};
    check(guest_ble_canonical_uuid(heart, 2, out) == 2 && memcmp(out, heart, 2) == 0 &&
            guest_ble_canonical_uuid(short_32, 4, out) == 2 && out[0] == 0x2a && out[1] == 0x37 &&
            guest_ble_canonical_uuid(long_32, 4, out) == 16 && memcmp(out, thirty_two, 16) == 0 &&
            guest_ble_canonical_uuid(nus, 16, out) == 16 && memcmp(out, nus, 16) == 0 &&
            guest_ble_canonical_uuid(nus, 3, out) == 0, "ble: canonical bytes of CoreBluetooth's UUIDs");
    check([guest_ble_uuid_text(heart, 2) isEqualToString:@"180D"] &&
            [guest_ble_uuid_text(nus, 16) isEqualToString:@"6E400001-B5A3-F393-E0A9-E50E24DCCA9E"] &&
            guest_ble_uuid_text(nus, 4) == nil, "ble: UUID text");
    static const uint8_t value[] = {0x00, 0xab, 0x10, 0xff};
    check([guest_ble_hex([NSData dataWithBytes:value length:4]) isEqualToString:@"00ab10ff"] &&
            [guest_ble_hex([NSData data]) isEqualToString:@""], "ble: values as hex");
    uint8_t every[256];
    NSMutableString *every_hex = [NSMutableString string];
    for (int i = 0; i < 256; i++) {
        every[i] = (uint8_t) i;
        [every_hex appendFormat:@"%02x", i];
    }
    check([guest_ble_hex([NSData dataWithBytes:every length:256]) isEqualToString:every_hex],
            "ble: every byte value as hex");

    NSMutableString *long_name = [NSMutableString string];
    for (int i = 0; i < 100; i++)
        [long_name appendString:@"a"];
    NSString *cut = guest_ble_name(long_name);
    check([guest_ble_name(@"Heart\u202Erate\n strap\t1") isEqualToString:@"Heartrate strap 1"] &&
            [guest_ble_name(@"\x1b[31mred\x07") isEqualToString:@"[31mred"] &&
            [guest_ble_name(@"\u2067x\u2069\u200f") isEqualToString:@"x"] &&
            cut.length == GUEST_BLE_NAME_MAX + 1 && [cut hasSuffix:@"…"] &&
            guest_ble_name(@"\x01\x1b \u202e") == nil && guest_ble_name(nil) == nil &&
            guest_ble_name((NSString *) (id) @5) == nil,
            "ble: device names lose controls and bidirectional characters, and are cut");
    check(guest_ble_name_matches(@"Board", "Board") && guest_ble_name_matches(@"Café", "Caf\xc3\xa9") &&
            guest_ble_name_matches(long_name, long_name.UTF8String),
            "ble: name: matches the advertised name exactly");
    check(!guest_ble_name_matches(@"Board‮", "Board") && !guest_ble_name_matches(@"Bo\nard", "Bo ard") &&
            !guest_ble_name_matches(@"Board ", "Board") && !guest_ble_name_matches(@"board", "Board") &&
            !guest_ble_name_matches(@"Café", "Caf\xc3\xa9") && !guest_ble_name_matches(long_name, cut.UTF8String) && !guest_ble_name_matches(nil, "Board") &&
            !guest_ble_name_matches((NSString *) (id) @5, "5") && !guest_ble_name_matches(@"Board", NULL),
            "ble: a name that only looks the same, cleaned, cut or normalised, is no match");
    NSString *detail = guest_ble_device_detail(long_name.UTF8String, true);
    check([guest_ble_device_detail("Strap (read only, nothing is sent)", true)
                    isEqualToString:@"the device named \"Strap (read only, nothing is sent)\""] &&
            [guest_ble_device_detail("Lamp\n\x1b[2J\xe2\x80\xae" "1", true) isEqualToString:@"the device named \"Lamp [2J1\""] &&
            [detail hasPrefix:@"the device named \"aaa"] && [detail hasSuffix:@"…\""] &&
            detail.length == strlen("the device named \"\"") + GUEST_BLE_DETAIL_MAX + 1 &&
            [guest_ble_device_detail("6E400001-B5A3-F393-E0A9-E50E24DCCA9E", false)
                    isEqualToString:@"device 6E400001-B5A3-F393-E0A9-E50E24DCCA9E"],
            "ble: the prompt names a device by name in quotes, cleaned and cut");

    check([guest_ble_properties(0x02 | 0x10) isEqual:(@[@"read", @"notify"])] &&
            [guest_ble_properties(0x04 | 0x08 | 0x20) isEqual:(@[@"write-without-response", @"write", @"indicate"])] &&
            [guest_ble_properties(0x01 | 0x40 | 0x80 | 0x100) isEqual:(@[@"broadcast", @"signed-write", @"extended"])] &&
            guest_ble_properties(0).count == 0, "ble: characteristic properties");

    NSMutableData *bytes = [NSMutableData dataWithLength:600];
    ((uint8_t *) bytes.mutableBytes)[599] = 7;
    NSArray<NSData *> *pieces = guest_ble_split([bytes subdataWithRange:NSMakeRange(0, 45)], 20);
    check(pieces.count == 3 && pieces[0].length == 20 && pieces[1].length == 20 && pieces[2].length == 5,
            "ble: writes split to the size the connection takes");
    pieces = guest_ble_split([bytes subdataWithRange:NSMakeRange(0, 41)], 0);
    check(pieces.count == 3 && pieces[2].length == 1, "ble: an unknown size counts as 20");
    pieces = guest_ble_split(bytes, 100000);
    check(pieces.count == 2 && pieces[0].length == 512 && pieces[1].length == 88 &&
            ((const uint8_t *) pieces[1].bytes)[87] == 7, "ble: pieces are at most 512 bytes, in order");
    check(guest_ble_split([NSData data], 20).count == 0, "ble: nothing to write gives no pieces");

    NSMutableArray *many = [NSMutableArray array];
    for (int i = 0; i < 20; i++)
        [many addObject:[NSString stringWithFormat:@"%04X", i]];
    NSDictionary *near = guest_ble_device(@"B", @"Strap\n\u202e", -40, @[@"180D", @"180F"], 1);
    NSDictionary *far = guest_ble_device(@"A", nil, -80, many, 0);
    NSDictionary *unknown = guest_ble_device(@"C", @"", 127, nil, -1);
    check([near[@"name"] isEqual:@"Strap"] && [far[@"name"] isEqual:[NSNull null]] &&
            [far[@"services"] count] == GUEST_BLE_ADVERTISED_MAX && [unknown[@"rssi"] isEqual:[NSNull null]] &&
            [unknown[@"connectable"] isEqual:[NSNull null]] && [unknown[@"services"] isEqual:@[]] &&
            [near[@"connectable"] isEqual:@YES], "ble: one device of a scan");
    NSString *text = string_of(guest_ble_scan_output(@[unknown, far, near], false));
    NSString *want = [NSString stringWithFormat:@"B\t-40\tconnectable\tStrap\t180D,180F\n"
            "A\t-80\tnot-connectable\t-\t%@\nC\t-\t-\t-\t-\n",
            [[many subarrayWithRange:NSMakeRange(0, GUEST_BLE_ADVERTISED_MAX)] componentsJoinedByString:@","]];
    check([text isEqualToString:want], "ble: scan lines, strongest first");
    NSData *json = guest_ble_scan_output(@[far, near], true);
    NSArray *decoded = [NSJSONSerialization JSONObjectWithData:json options:0 error:nil];
    check([decoded isKindOfClass:NSArray.class] && decoded.count == 2 && [decoded[0][@"identifier"] isEqual:@"B"] &&
            [string_of(json) hasSuffix:@"]\n"] && [string_of(json) hasPrefix:@"[{\"connectable\":true"],
            "ble: scan --json is one array with sorted keys");
    check([string_of(guest_ble_scan_output(@[], true)) isEqualToString:@"[]\n"] &&
            [string_of(guest_ble_scan_output(@[], false)) isEqualToString:@""], "ble: a scan that saw nothing");
    check([string_of(guest_json_array_line(@[@"\u2028", @{@"a": @1}])) isEqualToString:@"[\"\\u2028\",{\"a\":1}]\n"],
            "ble: JSON arrays escape as objects do");

    NSDictionary *device = @{@"identifier": @"B", @"name": @"Strap", @"services": @[
        @{@"uuid": @"180D", @"characteristics": @[@{@"uuid": @"2A37", @"properties": @[@"notify"]},
                @{@"uuid": @"2A38", @"properties": @[@"read", @"write"]}]},
        @{@"uuid": @"180F", @"characteristics": @[@{@"uuid": @"2A19", @"properties": @[]}]}]};
    check([string_of(guest_ble_info_text(device)) isEqualToString:@"device B Strap\nservice 180D\n"
            "  characteristic 2A37 notify\n  characteristic 2A38 read,write\nservice 180F\n  characteristic 2A19 -\n"] &&
            [string_of(guest_ble_info_text(@{@"identifier": @"A", @"name": [NSNull null], @"services": @[]}))
                    isEqualToString:@"device A\n"], "ble: info text");
}

static bool mapped_is(int argc, const char **argv, const char **want, int want_count) {
    static const struct guest_long_option table[] = {
        {"json", "-j", false}, {"lang", "-l", true}, {"fast", "-f", false}, {NULL, NULL, false},
    };
    char *out[2 * 16 + 1];
    int count = guest_map_long_options(argc, (char **) argv, "l:d:", table, out);
    if (count != want_count || out[count] != NULL)
        return false;
    for (int i = 0; i < count; i++) {
        if (strcmp(out[i], want[i]) != 0)
            return false;
    }
    return true;
}

static void test_long_options(void) {
    const char *a[] = {"ocr", "--json", "--lang", "en-US", "--fast", "x.png"};
    const char *a_want[] = {"ocr", "-j", "-l", "en-US", "-f", "x.png"};
    check(mapped_is(6, a, a_want, 6), "long options become short ones");
    const char *b[] = {"ocr", "--lang=de-DE,en-US", "-"};
    const char *b_want[] = {"ocr", "-l", "de-DE,en-US", "-"};
    check(mapped_is(3, b, b_want, 4), "--NAME=VALUE splits");
    const char *c[] = {"ocr", "-d", "--json", "--", "--fast"};
    const char *c_want[] = {"ocr", "-d", "--json", "--", "--fast"};
    check(mapped_is(5, c, c_want, 5), "values and arguments after -- stay");
    const char *d[] = {"ocr", "--json=1", "--jsonx", "--lang", "--json"};
    const char *d_want[] = {"ocr", "--json=1", "--jsonx", "-l", "--json"};
    check(mapped_is(5, d, d_want, 5), "malformed long options stay, a value is never mapped");
    char *e_out[2 * 3 + 1];
    const char *e[] = {"ocr", "--fast", "--json"};
    static const struct guest_long_option table[] = {{"fast", "-f", false}, {"json", "-j", false}, {NULL, NULL, false}};
    int count = guest_map_long_options(3, (char **) e, "", table, e_out);
    __block int seen = 0;
    char *positional[4];
    int left = guest_parse_options(count, e_out, "fj", ^bool(char option, const char *value) {
        seen++;
        return true;
    }, positional);
    check(left == 0 && seen == 2, "mapped options parse");
}

static void test_dialog_values(void) {
    int y, m, d, h, min;
    check(guest_dialog_parse_date("2026-12-04", &y, &m, &d) && y == 2026 && m == 12 && d == 4, "date parses");
    check(guest_dialog_parse_date("2024-02-29", &y, &m, &d) && !guest_dialog_parse_date("2026-02-29", &y, &m, &d) &&
            !guest_dialog_parse_date("1900-02-29", &y, &m, &d) && guest_dialog_parse_date("2000-02-29", &y, &m, &d),
            "leap days");
    check(!guest_dialog_parse_date("2026-13-01", &y, &m, &d) && !guest_dialog_parse_date("2026-04-31", &y, &m, &d) &&
            !guest_dialog_parse_date("26-12-04", &y, &m, &d) && !guest_dialog_parse_date("2026-12-4", &y, &m, &d) &&
            !guest_dialog_parse_date("0000-01-01", &y, &m, &d) && !guest_dialog_parse_date("", &y, &m, &d),
            "bad dates are refused");
    check(guest_dialog_parse_time("07:30", &h, &min) && h == 7 && min == 30 && guest_dialog_parse_time("23:59", &h, &min),
            "time parses");
    check(!guest_dialog_parse_time("24:00", &h, &min) && !guest_dialog_parse_time("7:30", &h, &min) &&
            !guest_dialog_parse_time("07:60", &h, &min) && !guest_dialog_parse_time("07-30", &h, &min),
            "bad times are refused");
    long a, b;
    check(guest_dialog_parse_range("10,-5", &a, &b) && a == -5 && b == 10, "range in either order");
    check(!guest_dialog_parse_range("1,2,3", &a, &b) && !guest_dialog_parse_range("1", &a, &b) &&
            !guest_dialog_parse_range("x,2", &a, &b) && !guest_dialog_parse_range("1,2000000", &a, &b) &&
            !guest_dialog_parse_range(",2", &a, &b), "bad ranges are refused");
    check(guest_dialog_parse_integer("-7", &a) && a == -7 && !guest_dialog_parse_integer(" 7", &a) &&
            !guest_dialog_parse_integer("7.5", &a) && !guest_dialog_parse_integer("", &a), "integers");
}

static NSString *read_all(const uint8_t *bytes, size_t length) {
    struct guest_midi_reader *reader = calloc(1, sizeof(*reader));
    NSMutableArray<NSString *> *lines = [NSMutableArray array];
    guest_midi_read(reader, bytes, length, ^(const uint8_t *message, size_t count, bool partial) {
        NSString *line = guest_midi_line(guest_midi_describe(message, count));
        [lines addObject:partial ? [line stringByAppendingString:@" (part)"] : line];
    });
    free(reader);
    return [lines componentsJoinedByString:@"|"];
}

static void test_midi(void) {
    check(guest_midi_server_gone(-10830) && guest_midi_server_gone(-10831) && guest_midi_server_gone(-10837) &&
            guest_midi_server_gone(-10838) && guest_midi_server_gone(-10839),
            "a lost MIDI server rebuilds the client and port");
    check(!guest_midi_server_gone(0) && !guest_midi_server_gone(-10834) && !guest_midi_server_gone(-10842) &&
            !guest_midi_server_gone(-10844) && !guest_midi_server_gone(-50),
            "an unknown endpoint, a refusal or a bad argument does not");
    const char *error = NULL;
    const uint8_t note[] = {0x90, 0x3c, 0x64, 0x80, 0x3c, 0x00};
    check(guest_midi_validate(note, sizeof(note), &error), "note on and off are complete messages");
    const uint8_t sysex[] = {0xf0, 0x7e, 0x7f, 0x06, 0x01, 0xf7, 0xf8};
    check(guest_midi_validate(sysex, sizeof(sysex), &error), "sysex and clock");
    const uint8_t running[] = {0x90, 0x3c, 0x64, 0x3e, 0x64};
    check(!guest_midi_validate(running, sizeof(running), &error), "running status is refused when sending");
    const uint8_t short_message[] = {0x90, 0x3c};
    check(!guest_midi_validate(short_message, sizeof(short_message), &error), "a short message is refused");
    const uint8_t open_sysex[] = {0xf0, 0x01, 0x02};
    check(!guest_midi_validate(open_sysex, sizeof(open_sysex), &error), "an unended sysex is refused");
    const uint8_t undefined[] = {0xf4};
    check(!guest_midi_validate(undefined, sizeof(undefined), &error) && !guest_midi_validate(note, 0, &error),
            "undefined status and nothing are refused");
    const uint8_t interrupted[] = {0x90, 0x3c, 0xf8, 0x64};
    check(!guest_midi_validate(interrupted, sizeof(interrupted), &error), "a status byte inside a message is refused");

    uint8_t out[16];
    const char *a[] = {"90", "3C", "64"};
    check(guest_midi_parse_hex(3, (char **) a, out, sizeof(out)) == 3 && out[0] == 0x90 && out[1] == 0x3c &&
            out[2] == 0x64, "hex bytes as arguments");
    const char *b[] = {"0x903c64, 80 3c 00"};
    check(guest_midi_parse_hex(1, (char **) b, out, sizeof(out)) == 6 && out[3] == 0x80, "hex in one argument");
    const char *c[] = {"9"}, *d[] = {"zz"}, *e[] = {"90", "3g"};
    check(guest_midi_parse_hex(1, (char **) c, out, sizeof(out)) == -1 &&
            guest_midi_parse_hex(1, (char **) d, out, sizeof(out)) == -1 &&
            guest_midi_parse_hex(2, (char **) e, out, sizeof(out)) == -1, "bad hex is refused");
    const char *f[] = {"9090909090"};
    check(guest_midi_parse_hex(1, (char **) f, out, 4) == -1, "too many bytes are refused");

    check([read_all(note, sizeof(note)) isEqualToString:
            @"90 3c 64  note-on channel=1 note=60 velocity=100|80 3c 00  note-off channel=1 note=60 velocity=0"],
            "notes are read");
    check([read_all(running, sizeof(running)) isEqualToString:
            @"90 3c 64  note-on channel=1 note=60 velocity=100|90 3e 64  note-on channel=1 note=62 velocity=100"],
            "running status is followed when reading");
    check([read_all(interrupted, sizeof(interrupted)) isEqualToString:
            @"f8  clock|90 3c 64  note-on channel=1 note=60 velocity=100"], "real-time bytes inside a message");
    const uint8_t bend[] = {0xe1, 0x00, 0x40, 0xb0, 0x07, 0x7f, 0xc9, 0x05};
    check([read_all(bend, sizeof(bend)) isEqualToString:@"e1 00 40  pitch-bend channel=2 value=0|"
            "b0 07 7f  control-change channel=1 controller=7 value=127|c9 05  program-change channel=10 program=5"],
            "pitch bend, control and program change");
    check([read_all(sysex, sizeof(sysex)) isEqualToString:@"f0 7e 7f 06 01 f7  sysex length=6|f8  clock"],
            "sysex is read whole");
    const uint8_t stray[] = {0x40, 0x41, 0xf2, 0x10, 0x20};
    check([read_all(stray, sizeof(stray)) isEqualToString:@"f2 10 20  song-position value=4112"],
            "stray data bytes are dropped");

    // A sysex split across two deliveries and one longer than the buffer.
    struct guest_midi_reader *reader = calloc(1, sizeof(*reader));
    __block int whole = 0, parts = 0;
    __block size_t total = 0;
    void (^count)(const uint8_t *, size_t, bool) = ^(const uint8_t *message, size_t length, bool partial) {
        if (partial)
            parts++;
        else
            whole++;
        total += length;
    };
    uint8_t first[] = {0xf0, 0x01}, second[] = {0x02, 0xf7};
    guest_midi_read(reader, first, sizeof(first), count);
    guest_midi_read(reader, second, sizeof(second), count);
    check(whole == 1 && parts == 0 && total == 4, "a sysex across deliveries");
    whole = parts = 0;
    total = 0;
    size_t big = GUEST_MIDI_MESSAGE_MAX + 100;
    uint8_t *long_sysex = calloc(big, 1);
    long_sysex[0] = 0xf0;
    long_sysex[big - 1] = 0xf7;
    guest_midi_read(reader, long_sysex, big, count);
    check(whole == 1 && parts == 1 && total == big, "a long sysex is read in parts");
    free(long_sysex);
    free(reader);
}

static TermiosJobRequest *job_request(NSString *name) {
    TermiosJobRequest *request = [TermiosJobRequest new];
    request.templateName = name;
    return request;
}

static void test_queue_job(void) {
    NSError *error = nil;
    check(termios_job_check(job_request(@"charger-tests"), &error), "job: a template name");
    check(termios_job_check(job_request(@"a_1-B"), &error), "job: letters, digits, - and _");
    check(!termios_job_check(job_request(nil), &error) && error.code == TermiosRunErrorInvalid &&
            [error.localizedDescription containsString:@"template"], "job: a template is required");
    check(!termios_job_check(job_request(@"-x"), &error), "job: a name cannot start with -");
    check(!termios_job_check(job_request(@"../x"), &error), "job: a name is never a path");
    check(!termios_job_check(job_request(@"a b"), &error), "job: no spaces");
    check(!termios_job_check(job_request(@"x\n"), &error), "job: no line break at the end");
    check(!termios_job_check(job_request([@"" stringByPaddingToLength:41 withString:@"a" startingAtIndex:0]), &error) &&
            termios_job_check(job_request([@"" stringByPaddingToLength:40 withString:@"a" startingAtIndex:0]), &error),
            "job: at most 40 characters");
    TermiosJobRequest *request = job_request(@"t");
    request.idempotencyKey = @"app.charger-tests.2026-11-30";
    check(termios_job_check(request, &error), "job: an idempotency key");
    request.idempotencyKey = @"has space";
    check(!termios_job_check(request, &error) && [error.localizedDescription containsString:@"idempotency"],
            "job: an invalid key is refused");
    request.idempotencyKey = nil;
    request.input = @"a\0b";
    check(!termios_job_check(request, &error), "job: NUL in the input");
    request.input = [@"" stringByPaddingToLength:TERMIOS_JOB_INPUT_LIMIT + 1 withString:@"x" startingAtIndex:0];
    check(!termios_job_check(request, &error), "job: input over 60 KiB");
    request.input = @"text with \"quotes\", é and a\nline break";
    request.notify = (TermiosJobNotify) 7;
    check(!termios_job_check(request, &error), "job: an unknown notify value");
    request.notify = TermiosJobNotifyFailure;
    check(termios_job_check(request, &error), "job: input with quotes and line breaks");

    NSDate *date = [NSDate dateWithTimeIntervalSince1970:1796072645]; // 2026-11-30T21:04:05Z
    NSString *jobID = termios_job_id(date, 0x3f2a9c1d);
    check([jobID isEqualToString:@"app-20261130T210405Z-3f2a9c1d"], "job: the ID format of the contract");
    check([termios_job_id(date, 0x1) hasSuffix:@"-00000001"], "job: eight hexadecimal digits");

    request.idempotencyKey = @"k1";
    NSData *content = termios_job_content(request, jobID, date);
    NSDictionary *job = content != nil ? [NSJSONSerialization JSONObjectWithData:content options:0 error:nil] : nil;
    NSSet *keys = [NSSet setWithArray:@[@"format", @"id", @"source", @"template", @"origin", @"input",
            @"idempotency_key", @"notify", @"created"]];
    check([[NSSet setWithArray:job.allKeys] isEqualToSet:keys], "job content: exactly the contract's fields");
    check([job[@"format"] isEqual:@"termios-job/1"] && [job[@"id"] isEqual:jobID] && [job[@"source"] isEqual:@"app"] &&
            [job[@"template"] isEqual:@"t"] && [job[@"notify"] isEqual:@"failure"] &&
            [job[@"created"] isEqual:@"2026-11-30T21:04:05Z"] && [job[@"origin"] isEqual:@"intent:Queue Job"] &&
            [job[@"input"] isEqual:request.input] && [job[@"idempotency_key"] isEqual:@"k1"],
            "job content: values");
    check(job[@"argv"] == nil && job[@"script"] == nil && job[@"cwd"] == nil, "job content: never a command");
    TermiosJobRequest *plain = job_request(@"t");
    plain.origin = @"shortcut:a\x1b[31mb\u202e";
    job = [NSJSONSerialization JSONObjectWithData:termios_job_content(plain, jobID, date) options:0 error:nil];
    check(job[@"input"] == nil && job[@"idempotency_key"] == nil && [job[@"notify"] isEqual:@"never"],
            "job content: empty parameters are left out");
    check([job[@"origin"] isEqual:@"shortcut:a?[31mb?"], "job content: control characters in origin are replaced");
    plain.input = [@"" stringByPaddingToLength:TERMIOS_JOB_INPUT_LIMIT withString:@"\x01" startingAtIndex:0];
    check(termios_job_content(plain, jobID, date) == nil, "job content: refused above 64 KiB once escaped");

    NSData *(^json)(NSString *) = ^NSData *(NSString *text) {
        return [text dataUsingEncoding:NSUTF8StringEncoding];
    };
    NSDictionary *pointer = termios_job_pointer(json(@"{\"format\": \"termios-jobd-status/1\", \"pid\": 42, "
            "\"uid\": 0, \"spool\": \"/root/.termios/spool\", \"wake\": \"/root/.termios/spool/wake\", "
            "\"watch\": \"fifo\"}"));
    check([pointer[@"pid"] isEqual:@42] && [pointer[@"uid"] isEqual:@0] &&
            [pointer[@"spool"] isEqual:@"/root/.termios/spool"] && [pointer[@"wake"] isEqual:@"/root/.termios/spool/wake"],
            "pointer: the daemon's status record");
    check(termios_job_pointer(json(@"{\"format\": \"termios-jobd-status/2\", \"pid\": 42, \"uid\": 0, "
            "\"spool\": \"/s\", \"wake\": \"/s/wake\"}")) == nil, "pointer: another format");
    check(termios_job_pointer(json(@"{\"format\": \"termios-jobd-status/1\", \"pid\": \"42\", \"uid\": 0, "
            "\"spool\": \"/s\", \"wake\": \"/s/wake\"}")) == nil, "pointer: a pid that is not a number");
    check(termios_job_pointer(json(@"{\"format\": \"termios-jobd-status/1\", \"pid\": 4.5, \"uid\": 0, "
            "\"spool\": \"/s\", \"wake\": \"/s/wake\"}")) == nil, "pointer: a fractional pid");
    check(termios_job_pointer(json(@"{\"format\": \"termios-jobd-status/1\", \"pid\": true, \"uid\": 0, "
            "\"spool\": \"/s\", \"wake\": \"/s/wake\"}")) == nil, "pointer: a boolean pid");
    check(termios_job_pointer(json(@"{\"format\": \"termios-jobd-status/1\", \"pid\": 42, \"uid\": 0, "
            "\"spool\": \"spool\", \"wake\": \"/s/wake\"}")) == nil, "pointer: a relative spool");
    check(termios_job_pointer(json(@"{\"format\": \"termios-jobd-status/1\", \"pid\": 42, \"uid\": 0, "
            "\"spool\": \"/s\\ud800\", \"wake\": \"/s/wake\"}")) == nil, "pointer: a spool without a UTF-8 form");
    check(termios_job_pointer(json(@"[1]")) == nil && termios_job_pointer(nil) == nil &&
            termios_job_pointer(json(@"{")) == nil, "pointer: not a record");
    NSData *(^argv)(const char *, size_t) = ^NSData *(const char *bytes, size_t size) {
        return [NSData dataWithBytes:bytes length:size];
    };
    static const char python_jobd[] = "/usr/bin/python3\0-I\0/usr/local/bin/termios-jobd\0--spool\0/root/.termios/spool";
    static const char dispatched_jobd[] = "termios\0jobd";
    static const char other[] = "/bin/sh\0-c\0sleep 60";
    check(termios_jobd_cmdline(argv(python_jobd, sizeof(python_jobd))),
            "jobd check: python3 running /usr/local/bin/termios-jobd with arguments");
    check(termios_jobd_cmdline(argv("termios-jobd", 12)), "jobd check: a bare name without a final NUL");
    check(!termios_jobd_cmdline(argv(dispatched_jobd, sizeof(dispatched_jobd))) &&
            !termios_jobd_cmdline(argv(other, sizeof(other))), "jobd check: another program");
    check(!termios_jobd_cmdline(nil) && !termios_jobd_cmdline([NSData data]),
            "jobd check: an empty or unreadable command line");

    check([termios_job_queued_message(jobID, YES) isEqualToString:@"Queued as app-20261130T210405Z-3f2a9c1d."],
            "queued: the message names the job");
    check([termios_job_queued_message(jobID, NO) containsString:@"waits"], "queued: says when it waits for the daemon");
    NSError *off = termios_job_denied_error(NO), *safe = termios_job_denied_error(YES);
    check(off.code == TermiosRunErrorNotAllowed && [off.localizedDescription containsString:
            @"Allow Shortcuts to queue jobs"], "queue gate: the error names the switch");
    check([safe.localizedDescription containsString:@"safe mode"], "queue gate: safe mode has its own error");
}

static void test_fault_log(void) {
    NSDate *date = nil;
    check(guest_fault_log_last([NSData data], &date) == nil && date == nil, "an empty fault log has no line");
    check(guest_fault_log_last([@"\n\n" dataUsingEncoding:NSUTF8StringEncoding], &date) == nil,
            "blank lines are no line");
    NSData *two = [@"1700000000 Termios: unrecovered host fault: signal 11 address 0x10\n"
            "1800000000 Termios: unrecovered host fault: signal 10 address 0x20 pc 0x1234\n"
            dataUsingEncoding:NSUTF8StringEncoding];
    NSString *line = guest_fault_log_last(two, &date);
    check([line isEqualToString:@"Termios: unrecovered host fault: signal 10 address 0x20 pc 0x1234"],
            "the last line, without its time");
    check(date != nil && date.timeIntervalSince1970 == 1800000000, "the time of the last line");
    const char odd[] = "Termios: no time\x01\xff";
    line = guest_fault_log_last([NSData dataWithBytes:odd length:sizeof(odd) - 1], &date);
    check([line isEqualToString:@"Termios: no time??"] && date == nil, "no time; control bytes shown as ?");
    NSMutableData *long_line = [[@"5 " dataUsingEncoding:NSUTF8StringEncoding] mutableCopy];
    [long_line increaseLengthBy:1000];
    memset((char *) long_line.mutableBytes + 2, 'a', 1000);
    check(guest_fault_log_last(long_line, NULL).length == 300, "a line is cut to 300 characters");
}

static void test_say_and_haptic(void) {
    NSArray *voices = @[
        @{@"identifier": @"com.apple.voice.compact.en-US.Samantha", @"name": @"Samantha", @"language": @"en-US"},
        @{@"identifier": @"com.apple.voice.compact.fr-FR.Thomas", @"name": @"Thomas", @"language": @"fr-FR"},
        @{@"identifier": @"com.apple.voice.compact.en-GB.Thomas", @"name": @"Thomas", @"language": @"en-GB"},
    ];
    check(guest_voice_index(voices, @"com.apple.voice.compact.fr-FR.Thomas", nil) == 1, "say -v: an identifier");
    check(guest_voice_index(voices, @"samantha", nil) == 0, "say -v: a name, ignoring case");
    check(guest_voice_index(voices, @"Thomas", nil) == 1, "say -v: the first voice of that name");
    check(guest_voice_index(voices, @"Thomas", @"en") == 2, "say -v: the name within -l's language");
    check(guest_voice_index(voices, @"Samantha", @"fr") == NSNotFound, "say -v: no such voice in that language");
    check(guest_voice_index(voices, @"Nobody", nil) == NSNotFound && guest_voice_index(voices, @"", nil) == NSNotFound,
            "say -v: an unknown or empty voice");
    long ms = 0;
    check(guest_parse_haptic_ms("1", &ms) && ms == 1 && guest_parse_haptic_ms("5000", &ms) && ms == 5000,
            "haptic -d: 1 to 5000 ms");
    check(!guest_parse_haptic_ms("0", &ms) && !guest_parse_haptic_ms("5001", &ms) && !guest_parse_haptic_ms("-5", &ms) &&
            !guest_parse_haptic_ms("10ms", &ms) && !guest_parse_haptic_ms("", &ms) && !guest_parse_haptic_ms(" 5", &ms) &&
            !guest_parse_haptic_ms("99999999999999999999", &ms), "haptic -d: out of range or not a number");
}

static void test_camera_entry(void) {
    NSDictionary *back = guest_camera_entry(@"com.apple.avfoundation.avcapturedevice.built-in_video:0",
            @"AVCaptureDeviceTypeBuiltInWideAngleCamera", 1, @"Back Camera");
    check([back[@"position"] isEqual:@"back"] && [back[@"type"] isEqual:@"wide-angle"] &&
            [back[@"name"] isEqual:@"Back Camera"] && [back[@"id"] hasSuffix:@"video:0"], "camera: the back camera");
    NSDictionary *front = guest_camera_entry(@"x", @"AVCaptureDeviceTypeBuiltInTrueDepthCamera", 2, nil);
    check([front[@"position"] isEqual:@"front"] && [front[@"type"] isEqual:@"true-depth"] && [front[@"name"] isEqual:@""],
            "camera: the front camera");
    NSDictionary *other = guest_camera_entry(@"y", @"AVCaptureDeviceTypeExternal", 0, @"USB");
    check([other[@"position"] isEqual:@"unspecified"] && [other[@"type"] isEqual:@"AVCaptureDeviceTypeExternal"],
            "camera: another type and no position");
    check([guest_camera_entry(@"z", @"AVCaptureDeviceTypeBuiltInLiDARDepthCamera", 1, @"")[@"type"]
            isEqual:@"lidar-depth"], "camera: LiDAR");
}

static void test_camera_sizes(void) {
    // Entries that are not size pairs, as a caller could pass them.
    NSArray *odd = @[@"x", @[@1]];
    NSArray *sizes = guest_camera_sizes([@[@[@4032, @3024], @[@1920, @1080], @[@4032, @3024], @[@8064, @6048],
            @[@0, @10], @[@12.5, @10], @[@3024, @4032]] arrayByAddingObjectsFromArray:odd]);
    check([sizes isEqual:(@[@{@"width": @8064, @"height": @6048}, @{@"width": @4032, @"height": @3024},
            @{@"width": @3024, @"height": @4032}, @{@"width": @1920, @"height": @1080}])],
            "camera sizes: each once, largest first, wider first at equal area, bad ones left out");
    check(guest_camera_sizes(@[]).count == 0, "camera sizes: none");
}

static void test_toast(void) {
    check([guest_toast_text(@"  hello\n") isEqual:@"hello"], "toast: trimmed");
    check([guest_toast_text(@"a\x1b[31mb\tc‮d") isEqual:@"a[31mb cd"], "toast: controls and bidi removed, tab a space");
    check([guest_toast_text(@"1\n2\n3\n4\n5\n6\n7\n8") isEqual:@"1\n2\n3\n4\n5\n6…"], "toast: at most 6 lines");
    NSString *long_text = [@"" stringByPaddingToLength:400 withString:@"x" startingAtIndex:0];
    NSString *cut = guest_toast_text(long_text);
    check(cut.length == GUEST_TOAST_MAX_CHARS + 1 && [cut hasSuffix:@"…"], "toast: at most 300 characters");
    check(guest_toast_text(@"\x01\x02 ").length == 0 && guest_toast_text(nil).length == 0, "toast: nothing left");
    check([guest_toast_text(@"a b") isEqual:@"a\nb"], "toast: a line separator is a line break");
    uint32_t color = 0;
    check(guest_parse_color("#FF0000", &color) && color == 0xffff0000u, "color: #RRGGBB is opaque");
    check(guest_parse_color("#80ff0000", &color) && color == 0x80ff0000u, "color: #AARRGGBB");
    check(guest_parse_color("Teal", &color) && color == 0xff008080u, "color: a name in any case");
    check(guest_parse_color("lightgrey", &color) && color == 0xffcccccc, "color: the grey spellings");
    check(!guest_parse_color("#ff00", &color) && !guest_parse_color("#gg0000", &color) &&
            !guest_parse_color("orange", &color) && !guest_parse_color("", &color) && !guest_parse_color(NULL, &color),
            "color: anything else is refused");
    check(fabs(guest_contrast_ratio(0x000000, 0xffffff) - 21) < 0.01 && guest_contrast_ratio(0x123456, 0x123456) == 1 &&
            guest_contrast_ratio(0xff000000u, 0x00000000u) == 1, "contrast: 21 for black on white, 1 for one colour, alpha ignored");
    bool ignored = true;
    check(guest_toast_text_color(0x000000, true, 0xffff00, &ignored) == 0xffff00 && !ignored,
            "toast: a readable text colour is kept");
    check(guest_toast_text_color(0x000000, true, 0x000000, &ignored) == 0xffffff && ignored,
            "toast: text in the background colour is replaced by white on black");
    check(guest_toast_text_color(0xffffff, true, 0xffffff, &ignored) == 0x000000 && ignored,
            "toast: and by black on white");
    check(guest_toast_text_color(0x202020, true, 0x303030, &ignored) == 0xffffff && ignored,
            "toast: a colour close to the background is replaced");
    check(guest_toast_text_color(0xffff00, false, 0, &ignored) == 0x000000 && !ignored,
            "toast: without a text colour, the one that reads on the background");
    check(guest_toast_text_color(0x000000, true, 0x00ffffffu, &ignored) == 0xffffff && !ignored,
            "toast: the text's alpha is ignored, so a transparent colour shows opaque");
}

static void test_sms(void) {
    NSString *error = nil;
    NSArray *numbers = guest_sms_recipients("+1 555-123-4567,0123 456", &error);
    check([numbers isEqual:(@[@"+15551234567", @"0123456"])], "sms: numbers without spaces and hyphens");
    check(guest_sms_recipients("*21#", &error) == nil && [error containsString:@"service code"], "sms: no service codes");
    check(guest_sms_recipients("555,", &error) == nil && [error containsString:@"empty"], "sms: no empty recipient");
    check(guest_sms_recipients("12+3", &error) == nil && guest_sms_recipients("+ -", &error) == nil &&
            guest_sms_recipients("555; reboot", &error) == nil && guest_sms_recipients("a@example.com", &error) == nil,
            "sms: only digits and a leading +");
    check(guest_sms_recipients("123456789012345678901234567890123", &error) == nil &&
            [error containsString:@"too long"], "sms: at most 32 digits");
    check(guest_sms_recipients("1,2,3,4,5,6,7,8,9,10", &error).count == 10 &&
            guest_sms_recipients("1,2,3,4,5,6,7,8,9,10,11", &error) == nil, "sms: at most 10 recipients");
    check([guest_sms_text(@"hi\x07 there\n", &error) isEqual:@"hi there\n"], "sms: controls removed, newline kept");
    check(guest_sms_text(@" \n", &error) == nil && [error containsString:@"no text"], "sms: empty text refused");
    NSString *long_text = [@"" stringByPaddingToLength:GUEST_SMS_TEXT_MAX + 1 withString:@"x" startingAtIndex:0];
    check(guest_sms_text(long_text, &error) == nil && [error containsString:@"longer"], "sms: text limit");
}

// A root import never replaces a root that is there, also under a name that
// differs only in Unicode normalization.
static void test_roots_import(void) {
    NSFileManager *manager = NSFileManager.defaultManager;
    NSURL *base = [manager.temporaryDirectory URLByAppendingPathComponent:NSProcessInfo.processInfo.globallyUniqueString];
    [manager createDirectoryAtURL:base withIntermediateDirectories:YES attributes:nil error:nil];
    NSURL *(^unpacked)(NSString *) = ^NSURL *(NSString *text) {
        NSURL *dir = [base URLByAppendingPathComponent:NSProcessInfo.processInfo.globallyUniqueString];
        [manager createDirectoryAtURL:dir withIntermediateDirectories:YES attributes:nil error:nil];
        [[text dataUsingEncoding:NSUTF8StringEncoding] writeToURL:[dir URLByAppendingPathComponent:@"marker"] atomically:NO];
        return dir;
    };
    NSString *(^marker)(NSURL *) = ^NSString *(NSURL *dir) {
        NSData *data = [NSData dataWithContentsOfURL:[dir URLByAppendingPathComponent:@"marker"]];
        return data != nil ? [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] : nil;
    };

    NSURL *existing = [base URLByAppendingPathComponent:@"alpine"];
    [manager moveItemAtURL:unpacked(@"mine") toURL:existing error:nil];
    NSURL *temporary = unpacked(@"imported");
    NSError *error = nil;
    check(!roots_import_move(manager, temporary, existing, &error) && error.code == EEXIST,
            "roots: an import onto a root that is there is refused");
    check([marker(existing) isEqualToString:@"mine"], "roots: the root that was there is kept, data included");
    check(![manager fileExistsAtPath:temporary.path], "roots: the unpacked copy is removed");

    NSURL *dangling = [base URLByAppendingPathComponent:@"link"];
    [manager createSymbolicLinkAtURL:dangling withDestinationURL:[base URLByAppendingPathComponent:@"nowhere"] error:nil];
    temporary = unpacked(@"imported");
    check(!roots_import_move(manager, temporary, dangling, NULL) &&
            [manager destinationOfSymbolicLinkAtPath:dangling.path error:nil] != nil,
            "roots: a link at the name is refused and kept");

    NSURL *fresh = [base URLByAppendingPathComponent:@"fresh"];
    temporary = unpacked(@"imported");
    check(roots_import_move(manager, temporary, fresh, &error) && [marker(fresh) isEqualToString:@"imported"] &&
            ![manager fileExistsAtPath:temporary.path], "roots: an import under a new name is moved in place");
    [manager removeItemAtURL:base error:nil];

    NSString *composed = @"Caf\u00e9", *decomposed = @"Cafe\u0301";
    check(![composed isEqualToString:decomposed], "roots: the two spellings differ as strings");
    check(roots_name_taken(@[@"alpine", composed], decomposed) && roots_name_taken(@[decomposed], composed),
            "roots: a name that differs only in normalization is taken");
    check(!roots_name_taken(@[@"alpine", composed], @"Cafe"), "roots: another name is free");

    // A rename checks the new name, not the old one.
    NSArray *roots = @[@"alpine", composed, @"work"];
    check(roots_rename_problem(roots, @"work", @"") != nil, "roots: a rename to an empty name is refused");
    check(roots_rename_problem(roots, @"work", @"alpine/inner") != nil, "roots: a rename into another root is refused");
    check(roots_rename_problem(roots, @"work", @"..") != nil && roots_rename_problem(roots, @"work", @".") != nil,
            "roots: a rename to . or .. is refused");
    check(roots_rename_problem(roots, @"work", @"alpine") != nil, "roots: a rename onto another root is refused");
    check(roots_rename_problem(roots, @"work", decomposed) != nil,
            "roots: a rename onto another root's other normalization is refused");
    check(roots_rename_problem(roots, composed, decomposed) == nil,
            "roots: a root may take its own name in another normalization");
    check(roots_rename_problem(roots, @"work", @"Caf\u00e9 2") == nil, "roots: a free name is accepted");
}

static void test_contact_list(void) {
    NSArray *list = guest_contact_list([@[
        @{@"name": @"Zoë Example", @"numbers": @[@"+44 20 7946 0000", @"0161 496 0000"]},
        @{@"name": @"No Number", @"numbers": @[]},
        @{@"name": @"émile", @"numbers": @[@"", @"555 0100"]},
        @{@"name": @"adam\x1b[2J", @"numbers": @[@"555\n0199"]},
    ] arrayByAddingObject:(id) @"junk"]);
    check([list isEqual:(@[@{@"name": @"adam[2J", @"number": @"555 0199"}, @{@"name": @"émile", @"number": @"555 0100"},
            @{@"name": @"Zoë Example", @"number": @"+44 20 7946 0000"}])],
            "contact list: name and first number, sorted ignoring case and accents, contacts without a number left out");
    check(guest_contact_list(@[]).count == 0, "contact list: empty");
}

static void test_location(void) {
    struct guest_location_fix fix = {
        .latitude = 51.5, .longitude = -0.12, .horizontal_accuracy = 8,
        .altitude = 35.25, .vertical_accuracy = 4, .speed = 1.5, .speed_accuracy = 0.5,
        .course = 90, .course_accuracy = 10, .timestamp = 1800000000.25, .simulated = -1,
    };
    NSDictionary *json = guest_location_json(&fix, 1800000002.5);
    check([json[@"latitude"] isEqual:@51.5] && [json[@"longitude"] isEqual:@-0.12] && [json[@"accuracy"] isEqual:@8],
            "location: the position and its accuracy");
    check([json[@"altitude"] isEqual:@35.25] && [json[@"vertical_accuracy"] isEqual:@4], "location: altitude");
    check([json[@"speed"] isEqual:@1.5] && [json[@"speed_accuracy"] isEqual:@0.5] && [json[@"course"] isEqual:@90] &&
            [json[@"course_accuracy"] isEqual:@10], "location: speed and course");
    check([json[@"timestamp"] isEqual:@"2027-01-15T08:00:00.250Z"], "location: ISO 8601 time in UTC");
    check([json[@"age"] isEqual:@2.25], "location: age in seconds");
    check(json[@"floor"] == [NSNull null] && json[@"simulated"] == nil, "location: no floor, simulated unknown");
    fix.vertical_accuracy = 0;
    fix.speed = -1;
    fix.speed_accuracy = 2;
    fix.course = -1;
    fix.course_accuracy = 3;
    fix.has_floor = true;
    fix.floor = 2;
    fix.simulated = 1;
    json = guest_location_json(&fix, 1700000000);
    check(json[@"altitude"] == [NSNull null] && json[@"vertical_accuracy"] == [NSNull null],
            "location: no altitude without a vertical accuracy");
    check(json[@"speed"] == [NSNull null] && json[@"speed_accuracy"] == [NSNull null] &&
            json[@"course"] == [NSNull null] && json[@"course_accuracy"] == [NSNull null],
            "location: negative speed and course are null, with their accuracies");
    check([json[@"floor"] isEqual:@2] && [json[@"simulated"] isEqual:@YES], "location: floor and simulated");
    check([json[@"age"] isEqual:@0], "location: a time in the future has age 0");
    fix.horizontal_accuracy = -1;
    check(guest_location_json(&fix, 0) == nil, "location: a negative accuracy means no position");
    fix.horizontal_accuracy = 5;
    fix.latitude = 91;
    check(guest_location_json(&fix, 0) == nil, "location: a latitude out of range is no position");
    check(guest_location_json(NULL, 0) == nil, "location: no fix");
}

static void test_widget_snapshot(void) {
    // Lines: escapes, control and bidirectional characters removed, not replaced.
    NSArray *lines = widget_snapshot_lines(@"one\n\x1b[1;32m  two\x1b[0m\r\nev‮il⁦x⁩\x07\nbar\tbaz   \n\n\n", 12);
    check([lines isEqual:@[@"one", @"  two", @"evilx", @"bar    baz"]],
            "widgets: escapes, controls and bidirectional characters are removed; leading spaces stay");
    check(widget_snapshot_lines(nil, 5).count == 0 && widget_snapshot_lines(@"a", 0).count == 0,
            "widgets: no screen, no lines");
    NSMutableString *many = [NSMutableString string];
    for (int i = 0; i < 40; i++)
        [many appendFormat:@"line %d %@\n", i, [@"" stringByPaddingToLength:100 withString:@"x" startingAtIndex:0]];
    lines = widget_snapshot_lines(many, WIDGET_SNAPSHOT_LINES);
    check(lines.count == WIDGET_SNAPSHOT_LINES && [lines.lastObject hasPrefix:@"line 39 "] &&
            [lines.lastObject length] == WIDGET_SNAPSHOT_LINE_CHARS, "widgets: the last lines, each cut to the width");
    check([widget_snapshot_clean_line(@"ééé", 2) isEqual:@"éé"],
            "widgets: a composed character is never split");

    NSArray *kept = sessions_kept_list(@[
        @{@"name": @"agent", @"state": @"alive", @"attached": @YES, @"last_output": @1797244205, @"directory": @"/root",
          @"command": @"a"},
        @{@"name": @"old", @"state": @"stopped", @"attached": [NSNull null], @"last_output": [NSNull null],
          @"directory": @"/", @"command": @"b"},
        @{@"name": @"bad name", @"state": @"alive", @"directory": @"/", @"command": @"c"},
        @{@"name": @"odd", @"state": @"‮alive", @"directory": @"/", @"command": @"d"},
    ]);
    NSDictionary *screens = @{@"agent": @"hello\n\x1b]8;;http://example.com\x07link\x1b]8;;\x07\n", @"old": @"secret"};
    NSDictionary *snapshot = widget_snapshot(kept, screens, YES, 1797244300.5);
    NSArray *sessions = snapshot[@"sessions"];
    check([snapshot[@"format"] isEqual:WIDGET_SNAPSHOT_FORMAT] && [snapshot[@"generated"] isEqual:@1797244300] &&
            [snapshot[@"text"] isEqual:@YES], "widgets: format, time and text setting");
    check(sessions.count == 3, "widgets: a name termios keep would refuse is left out");
    check([sessions[0] isEqual:@{@"name": @"agent", @"state": @"running", @"attached": @YES,
            @"last_output": @1797244205, @"lines": @[@"hello", @"link"]}],
            "widgets: a running program with its lines, without the link target");
    check([sessions[1] isEqual:@{@"name": @"old", @"state": @"stopped", @"attached": @NO}],
            "widgets: a stopped program has no lines even when a screen was given");
    check([sessions[2][@"state"] isEqual:@"unknown"], "widgets: a state outside the fixed set is unknown");
    NSDictionary *plain = widget_snapshot(kept, screens, NO, 1797244300);
    check(plain[@"sessions"][0][@"lines"] == nil && [plain[@"text"] isEqual:@NO],
            "widgets: no text with the setting off");
    check(widget_snapshot_same(snapshot, widget_snapshot(kept, screens, YES, 1797249999)) &&
            !widget_snapshot_same(snapshot, plain), "widgets: snapshots compare without their time");
    NSDictionary *stopped = widget_snapshot_stopped(snapshot, 1797244400);
    check([stopped[@"sessions"][0] isEqual:@{@"name": @"agent", @"state": @"stopped", @"attached": @NO,
            @"last_output": @1797244205}], "widgets: when the app ends, running programs become stopped");

    // Bounds: programs, and the file size.
    NSMutableArray *rows = [NSMutableArray array];
    NSMutableDictionary *big = [NSMutableDictionary dictionary];
    NSString *wide = [@"" stringByPaddingToLength:WIDGET_SNAPSHOT_LINE_CHARS withString:@"\U0001F642" startingAtIndex:0];
    NSMutableString *screen = [NSMutableString string];
    for (int i = 0; i < 20; i++)
        [screen appendFormat:@"%@\n", wide];
    for (int i = 0; i < 30; i++) {
        NSString *name = [NSString stringWithFormat:@"p%d", i];
        [rows addObject:@{@"name": name, @"state": @"alive", @"directory": @"/", @"command": @"x"}];
        big[name] = screen;
    }
    NSDictionary *full = widget_snapshot(sessions_kept_list(rows), big, YES, 1797244300);
    check([full[@"sessions"] count] == WIDGET_SNAPSHOT_SESSIONS, "widgets: at most the session limit");
    check(widget_snapshot_data(full).length <= WIDGET_SNAPSHOT_BYTES, "widgets: the file stays within its size");
    check([full[@"sessions"][0][@"lines"] count] > 0, "widgets: the first programs keep their lines");

    // Only what a widget draws counts as a change.
    NSMutableArray *later = [kept mutableCopy];
    NSMutableDictionary *busy = [later[0] mutableCopy];
    busy[@"last_output"] = @1797244299;
    later[0] = busy;
    check(widget_snapshot_same(snapshot, widget_snapshot(later, screens, YES, 1797244300)),
            "widgets: a new last output time alone is no change");
    NSMutableDictionary *detached = [busy mutableCopy];
    detached[@"attached"] = @NO;
    later[0] = detached;
    check(!widget_snapshot_same(snapshot, widget_snapshot(later, screens, YES, 1797244300)),
            "widgets: a change of attachment is a change");

    // Combining marks: at most WIDGET_SNAPSHOT_MARKS on one character.
    NSMutableString *pile = [NSMutableString stringWithString:@"a"];
    for (int i = 0; i < 300; i++)
        [pile appendString:@"\u0301"];
    [pile appendString:@"b"];
    NSString *bounded = widget_snapshot_clean_line(pile, WIDGET_SNAPSHOT_LINE_CHARS);
    check(bounded.length == 2 + WIDGET_SNAPSHOT_MARKS && [bounded hasSuffix:@"\u0301b"],
            "widgets: combining marks are bounded per character");
    check([widget_snapshot_clean_line(@"e\u0301\u0323", 5) isEqual:@"e\u0301\u0323"],
            "widgets: a few combining marks stay");

    // Waiting for you: the mark always, the question only with text on.
    NSArray *asking = sessions_kept_list(@[
        @{@"name": @"agent", @"state": @"alive", @"directory": @"/", @"command": @"a", @"waiting": @YES,
          @"waiting_text": [@"Apply the migration? " stringByPaddingToLength:100 withString:@"x" startingAtIndex:0]},
        @{@"name": @"quiet", @"state": @"alive", @"directory": @"/", @"command": @"b", @"waiting": @YES},
    ]);
    NSDictionary *ask = widget_snapshot(asking, nil, YES, 1797244300);
    NSDictionary *first = ask[@"sessions"][0], *second = ask[@"sessions"][1];
    check([first[@"waiting"] isEqual:@YES] && [first[@"waiting_text"] hasPrefix:@"Apply the migration? "] &&
            [first[@"waiting_text"] length] == WIDGET_SNAPSHOT_LINE_CHARS,
            "widgets: a waiting program with its question, cut to the width");
    check([second[@"waiting"] isEqual:@YES] && second[@"waiting_text"] == nil,
            "widgets: a waiting program without a question");
    NSDictionary *askPlain = widget_snapshot(asking, nil, NO, 1797244300);
    check([askPlain[@"sessions"][0][@"waiting"] isEqual:@YES] && askPlain[@"sessions"][0][@"waiting_text"] == nil,
            "widgets: the question only with the text setting on");
    check(!widget_snapshot_same(ask, widget_snapshot(sessions_kept_list(@[asking[0]]), nil, YES, 1797244300)) &&
            !widget_snapshot_same(widget_snapshot(asking, nil, NO, 1), widget_snapshot(@[@{@"name": @"agent",
            @"state": @"alive"}, asking[1]], nil, NO, 1)), "widgets: a new or ended mark is a change");
    // The setting turned off: the questions go at once with the lines.
    NSDictionary *withLines = widget_snapshot(asking, @{@"agent": @"hello\n"}, YES, 1797244300);
    NSDictionary *off = widget_snapshot_without_text(withLines);
    check([off[@"text"] isEqual:@NO] && [off[@"sessions"][0][@"waiting"] isEqual:@YES] &&
            off[@"sessions"][0][@"waiting_text"] == nil && off[@"sessions"][0][@"lines"] == nil &&
            widget_snapshot_checked(off) != nil, "widgets: text off removes the questions and the lines");
    NSMutableDictionary *textOff = [withLines mutableCopy];
    textOff[@"text"] = @NO;
    check(widget_snapshot_checked(textOff) == nil,
            "widgets: a snapshot with text off that holds a question or lines is refused");
    NSDictionary *askStopped = widget_snapshot_stopped(ask, 1797244400);
    check(askStopped[@"sessions"][0][@"waiting"] == nil && askStopped[@"sessions"][0][@"waiting_text"] == nil,
            "widgets: when the app ends, no program waits");
    id askRead = [NSJSONSerialization JSONObjectWithData:widget_snapshot_data(ask) options:0 error:nil];
    check([widget_snapshot_checked(askRead) isEqual:ask], "widgets: a snapshot with waiting programs reads back");
    NSMutableDictionary *badAsk = [ask mutableCopy];
    NSMutableDictionary *badSession = [first mutableCopy];
    badSession[@"waiting_text"] = @"a\nb";
    badAsk[@"sessions"] = @[badSession];
    check(widget_snapshot_checked(badAsk) == nil, "widgets: a question with a control character is refused");
    badSession = [first mutableCopy];
    badSession[@"state"] = @"stopped";
    badAsk[@"sessions"] = @[badSession];
    check(widget_snapshot_checked(badAsk) == nil, "widgets: a stopped program that waits is refused");
    badSession = [second mutableCopy];
    badSession[@"waiting"] = @1;
    badAsk[@"sessions"] = @[badSession];
    check(widget_snapshot_checked(badAsk) == nil, "widgets: a waiting mark that is not a boolean is refused");
    badSession = [first mutableCopy];
    [badSession removeObjectForKey:@"waiting"];
    badAsk[@"sessions"] = @[badSession];
    check(widget_snapshot_checked(badAsk) == nil, "widgets: a question without the mark is refused");

    // The guest's list may name a program twice: the first row counts.
    NSArray *twice = sessions_kept_list(@[
        @{@"name": @"agent", @"state": @"alive", @"directory": @"/", @"command": @"a"},
        @{@"name": @"agent", @"state": @"stopped", @"directory": @"/", @"command": @"b"},
    ]);
    NSArray *once = widget_snapshot(twice, nil, NO, 1797244300)[@"sessions"];
    check(once.count == 1 && [once[0][@"state"] isEqual:@"running"], "widgets: a name appears once, its first row");

    // Reading the file back.
    id read = [NSJSONSerialization JSONObjectWithData:widget_snapshot_data(snapshot) options:0 error:nil];
    check([widget_snapshot_checked(read) isEqual:snapshot], "widgets: the writer's snapshot reads back");
    check(widget_snapshot_checked(full) != nil && widget_snapshot_checked(stopped) != nil &&
            widget_snapshot_checked(widget_snapshot(@[], nil, NO, 1797244300)) != nil,
            "widgets: full, stopped and empty snapshots read back");
    NSMutableDictionary *bad = [read mutableCopy];
    bad[@"sessions"] = @[@{@"name": @"x y", @"state": @"running", @"attached": @NO}];
    check(widget_snapshot_checked(bad) == nil, "widgets: a bad name makes the file unreadable");
    bad[@"sessions"] = @[@"agent"];
    check(widget_snapshot_checked(bad) == nil, "widgets: an entry that is not an object makes the file unreadable");
    bad[@"sessions"] = @[@{@"name": @"agent", @"state": @"running", @"attached": @NO, @"lines": @[@"a\u202Eb"]}];
    check(widget_snapshot_checked(bad) == nil, "widgets: an uncleaned line makes the file unreadable");
    bad[@"sessions"] = read[@"sessions"];
    bad[@"format"] = @"termios-widgets/0";
    check(widget_snapshot_checked(bad) == nil && widget_snapshot_checked(@[]) == nil && widget_snapshot_checked(nil) == nil,
            "widgets: another format, or no object, is unreadable");
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    @autoreleasepool {
        test_shortcut_command();
        test_run_requests();
        test_queue_job();
        test_output_collector();
        test_options();
        test_long_options();
        test_dialog_values();
        test_midi();
        test_url_policy();
        test_text();
        test_json();
        test_hosts();
        test_viewport_and_keys();
        test_package();
        test_package_request();
        test_managed_decision();
        test_inbox_sweep();
        test_secret_store();
        test_image_options();
        test_clipboard_types();
        test_diff_page();
        test_image_queue();
        test_read_stream();
        test_pending_output();
        test_ble();
        test_fault_log();
        test_location();
        test_say_and_haptic();
        test_camera_entry();
        test_camera_sizes();
        test_toast();
        test_sms();
        test_contact_list();
        test_roots_import();
        test_sessions_text();
        test_sessions_names();
        test_sessions_sources();
        test_sessions_rows();
        test_sessions_report();
        test_sessions_lines();
        test_widget_snapshot();
    }
    printf("%d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
