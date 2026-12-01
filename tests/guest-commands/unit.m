// Unit tests for the pure guest-command helpers (app/GuestPure.m). Built and
// run on a Mac by .github/workflows/guest-commands-tests.yml:
//   clang -fobjc-arc -Wno-missing-field-initializers -DGUEST_ARM64=1 -Iapp -framework Foundation \
//       app/GuestPure.m app/GuestPolicyCore.c tests/guest-commands/unit.m -o unit && ./unit

#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#import "GuestPure.h"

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

int main(void) {
    @autoreleasepool {
        test_options();
        test_url_policy();
        test_text();
        test_json();
        test_hosts();
        test_viewport_and_keys();
        test_package();
        test_package_request();
        test_managed_decision();
    }
    printf("%d checks, %d failed\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
