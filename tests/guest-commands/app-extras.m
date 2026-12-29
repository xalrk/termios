// Unit tests for the Inbox hook's pure parts (app/InboxHookPure.m) and for
// imported fonts (app/ImportedFonts.m, against the real Core Text). Built and
// run on a Mac by tests/guest-commands/app-extras.sh, which
// .github/workflows/guest-commands-tests.yml runs.

#import <Foundation/Foundation.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#import "ImportedFonts.h"
#import "InboxHook.h"

static int failures, checks;

static void check(bool ok, const char *name) {
    checks++;
    if (!ok)
        failures++;
    printf("%s %s\n", ok ? "PASS" : "FAIL", name);
}

static void test_hook_line(void) {
    TermiosInboxHookLine *line = [[TermiosInboxHookLine alloc] initWithLimit:INBOX_HOOK_QUEUE_MAX];
    int entered = 0;
    for (int i = 0; i < INBOX_HOOK_QUEUE_MAX + 5; i++)
        entered += [line enter] ? 1 : 0;
    check(entered == INBOX_HOOK_QUEUE_MAX, "hook line: at most 16 wait");
    check(line.waiting == INBOX_HOOK_QUEUE_MAX, "hook line: waiting count");
    check(line.refused == 5, "hook line: refused count");
    [line leave];
    check([line enter], "hook line: a started hook frees its place");
    check(![line enter], "hook line: full again");
    for (int i = 0; i < INBOX_HOOK_QUEUE_MAX + 3; i++)
        [line leave];
    check(line.waiting == 0, "hook line: never below zero");

    // From many threads at once: never more than the limit inside.
    TermiosInboxHookLine *shared = [[TermiosInboxHookLine alloc] initWithLimit:4];
    __block int admitted = 0;
    NSObject *lock = [NSObject new];
    dispatch_apply(200, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^(size_t i) {
        if ([shared enter]) {
            @synchronized (lock) {
                admitted++;
            }
        }
    });
    check(admitted == 4 && shared.refused == 196, "hook line: bounded across threads");
}

static void test_hook_arguments(void) {
    NSArray<NSString *> *candidates = inbox_hook_candidates(@"/home/user");
    check([candidates isEqual:@[@"/home/user/bin/termios-inbox-hook", @"/home/user/bin/termux-file-editor"]],
            "hook candidates: termios hook first, then the Termux one");
    check([inbox_hook_candidates(@"/root/")[0] isEqualToString:@"/root/bin/termios-inbox-hook"],
            "hook candidates: home with a trailing slash");
    check([inbox_hook_candidates(@"")[0] isEqualToString:@"/bin/termios-inbox-hook"], "hook candidates: empty home");

    NSString *odd = @"/root/Inbox/-rf $(reboot) `id`; 'x\" *.txt";
    NSArray<NSString *> *argv = inbox_hook_argv(@"/root/bin/termios-inbox-hook", odd);
    check(argv.count == 2, "hook argv: exactly the hook and one argument");
    check([argv[1] isEqualToString:odd], "hook argv: the path is passed unchanged, as one entry");
    check(inbox_hook_argv(@"/root/bin/hook", @"Inbox/file") == nil, "hook argv: a relative path is refused");
    check(inbox_hook_argv(@"/root/bin/hook", @"-rf") == nil, "hook argv: an option-like path is refused");
    check(inbox_hook_argv(@"bin/hook", @"/root/Inbox/a") == nil, "hook argv: a relative hook is refused");
    check(inbox_hook_argv(@"/root/bin/hook", @"/root/Inbox/a\nb") == nil, "hook argv: a newline is refused");
    NSString *withNul = [NSString stringWithFormat:@"/root/Inbox/a%Cb", (unichar) 0];
    check(inbox_hook_argv(@"/root/bin/hook", withNul) == nil, "hook argv: a NUL is refused");
}

static void test_hook_environment(void) {
    NSArray<NSString *> *environment = inbox_hook_environment(@"/home/ana", @"ana", @"Europe/Paris",
            @"/home/ana/Inbox/a.txt");
    check([environment containsObject:@"HOME=/home/ana"], "hook environment: HOME");
    check([environment containsObject:@"USER=ana"] && [environment containsObject:@"LOGNAME=ana"],
            "hook environment: USER and LOGNAME");
    check([environment containsObject:@"TERM=dumb"], "hook environment: no terminal");
    check([environment containsObject:@"TZ=Europe/Paris"], "hook environment: TZ");
    check([environment containsObject:@"TERMIOS_INBOX_FILE=/home/ana/Inbox/a.txt"], "hook environment: the file");
    check([environment[0] hasPrefix:@"PATH=/home/ana/bin:"], "hook environment: PATH starts with ~/bin");
    NSArray<NSString *> *bad = inbox_hook_environment(@"/root", @"root", @"../../etc/x", @"/root/Inbox/a");
    BOOL hasTZ = NO;
    for (NSString *entry in bad)
        hasTZ = hasTZ || [entry hasPrefix:@"TZ="];
    check(!hasTZ, "hook environment: an unusable zone is left out");
}

static void test_hook_text(void) {
    NSString *event = inbox_hook_event(@"/root/bin/termios-inbox-hook", @"/root/Inbox/a.txt", 0, NO, 1.25,
            @"line one\nline two\n", nil);
    check([event isEqualToString:@"termios-inbox-hook /root/Inbox/a.txt: exit 0 in 1.2 s; output: line one line two"] ||
            [event isEqualToString:@"termios-inbox-hook /root/Inbox/a.txt: exit 0 in 1.3 s; output: line one line two"],
            "hook event: exit status, time and flattened output");
    NSString *timedOut = inbox_hook_event(@"/root/bin/termios-inbox-hook", @"/root/Inbox/a", -1, YES, 60, nil, nil);
    check([timedOut containsString:@"stopped after 60 s"], "hook event: timeout");
    NSString *signalled = inbox_hook_event(@"/root/bin/hook", @"/root/Inbox/a", 137, NO, 1, nil, nil);
    check([signalled containsString:@"status 137 (signal 9)"], "hook event: signal");
    NSString *notStarted = inbox_hook_event(@"/root/bin/hook", @"/root/Inbox/a", -1, NO, 0, nil, @"no such file");
    check([notStarted containsString:@"not started: no such file"], "hook event: not started");
    NSString *loud = [@"" stringByPaddingToLength:5000 withString:@"x\033" startingAtIndex:0];
    NSString *bounded = inbox_hook_event(@"/root/bin/hook", @"/root/Inbox/a", 0, NO, 1, loud, nil);
    check(bounded.length < 400, "hook event: output cut to a bounded length");
    check([bounded rangeOfString:@"\033"].location == NSNotFound, "hook event: control characters removed");
    NSString *notice = inbox_hook_notice(@"/root/bin/termios-inbox-hook", @"/root/Inbox/a\nb.txt", 2, NO, nil);
    check([notice isEqualToString:@"Inbox hook termios-inbox-hook for a b.txt: exit 2"], "hook notice");
    NSString *full = inbox_hook_full_event(@"/root/bin/hook", @"/root/Inbox/a\u202e\033[2Jb.txt", 16);
    check([full isEqualToString:@"hook /root/Inbox/a  [2Jb.txt: not run, 16 already waiting"],
            "hook event: a file not run for has its path cleaned");
}

static void test_font_helpers(void) {
    check(imported_font_extension_allowed(@"A.TTF") && imported_font_extension_allowed(@"b.otf") &&
            imported_font_extension_allowed(@"c.ttc"), "font: .ttf, .otf and .ttc allowed");
    check(!imported_font_extension_allowed(@"d.woff2") && !imported_font_extension_allowed(@"ttf"),
            "font: other files refused");
    check(imported_font_family_problem(@"Iosevka Term") == nil, "font family: plain name allowed");
    check(imported_font_family_problem(@"Bad\"Name") != nil, "font family: quote refused");
    check(imported_font_family_problem(@"Bad, Name") != nil, "font family: comma refused");
    check(imported_font_family_problem(@"Bad\\Name") != nil, "font family: backslash refused");
    check(imported_font_family_problem(@"Bad;Name") != nil, "font family: semicolon refused");
    check(imported_font_family_problem(@"Bad\nName") != nil, "font family: newline refused");
    check(imported_font_family_problem(@"monospace") != nil, "font family: generic name refused");
    check(imported_font_family_problem(@"") != nil, "font family: empty refused");
    check([imported_font_css_family(@"Iosevka") isEqualToString:@"\"Iosevka\", ui-monospace, monospace"],
            "font css family");
    check([imported_font_first_family(@"\"Iosevka\", ui-monospace, monospace") isEqualToString:@"Iosevka"],
            "font first family");
    check([imported_font_first_family(nil) isEqualToString:@""], "font first family of nil");
    check([imported_font_file_name(@"../x/My Font.TTF", 1) isEqualToString:@"My Font.ttf"], "font file name");
    check([imported_font_file_name(@".hidden.otf", 3) isEqualToString:@"_hidden-3.otf"],
            "font file name: hidden and numbered");
    check([imported_font_file_name(@"a:b.ttc", 1) isEqualToString:@"a_b.ttc"], "font file name: colon replaced");
}

static NSUInteger count_files(NSURL *directory) {
    return [NSFileManager.defaultManager contentsOfDirectoryAtPath:directory.path error:nil].count;
}

static void test_font_import(NSURL *work) {
    NSURL *fonts = [work URLByAppendingPathComponent:@"Fonts"];
    imported_fonts_set_directory(fonts);
    NSError *error = nil;

    NSURL *broken = [work URLByAppendingPathComponent:@"broken.ttf"];
    [[@"this is not a font, only text" dataUsingEncoding:NSUTF8StringEncoding] writeToURL:broken atomically:YES];
    check(imported_font_import(broken, &error) == nil && error != nil, "font import: a broken font is refused");
    printf("  (%s)\n", error.localizedDescription.UTF8String);
    check(count_files(fonts) == 0, "font import: the broken copy is deleted");

    error = nil;
    NSURL *text = [work URLByAppendingPathComponent:@"notes.txt"];
    [[@"x" dataUsingEncoding:NSUTF8StringEncoding] writeToURL:text atomically:YES];
    check(imported_font_import(text, &error) == nil && error != nil, "font import: wrong extension refused");

    error = nil;
    NSURL *large = [work URLByAppendingPathComponent:@"large.otf"];
    [NSFileManager.defaultManager createFileAtPath:large.path contents:nil attributes:nil];
    NSFileHandle *handle = [NSFileHandle fileHandleForWritingToURL:large error:nil];
    [handle truncateAtOffset:IMPORTED_FONT_MAX_BYTES + 1 error:nil];
    [handle closeFile];
    check(imported_font_import(large, &error) == nil && [error.localizedDescription containsString:@"20 MB"],
            "font import: larger than 20 MB refused");
    check(count_files(fonts) == 0, "font import: nothing kept after refusals");

    // A real TrueType font from the system, when one is there. A font whose
    // names match a system font may fail to register in the process; then
    // the refusal must still leave nothing behind.
    NSArray<NSString *> *candidates = @[@"/System/Library/Fonts/Supplemental/Courier New.ttf",
            @"/System/Library/Fonts/Supplemental/Andale Mono.ttf", @"/Library/Fonts/Arial Unicode.ttf"];
    NSURL *source = nil;
    for (NSString *candidate in candidates) {
        if ([NSFileManager.defaultManager fileExistsAtPath:candidate]) {
            source = [NSURL fileURLWithPath:candidate];
            break;
        }
    }
    if (source == nil) {
        printf("SKIP font import: no system TrueType font found\n");
        return;
    }
    NSURL *picked = [work URLByAppendingPathComponent:source.lastPathComponent];
    [NSFileManager.defaultManager copyItemAtURL:source toURL:picked error:nil];
    error = nil;
    TermiosImportedFont *font = imported_font_import(picked, &error);
    if (font == nil) {
        printf("SKIP font import of %s: %s\n", source.lastPathComponent.UTF8String,
                error.localizedDescription.UTF8String);
        check(count_files(fonts) == 0, "font import: a font that does not register is deleted");
        return;
    }
    check(font.family.length > 0, "font import: family read");
    check(imported_fonts().count == 1, "font import: listed");
    check(imported_font_for_css_family(font.cssFamily) != nil, "font import: found by its setting value");
    error = nil;
    check(imported_font_import(picked, &error) == nil && [error.localizedDescription containsString:@"already"],
            "font import: the same family twice refused");
    check(count_files(fonts) == 1, "font import: the duplicate copy is deleted");
    check(imported_font_remove(font, &error), "font import: removed");
    check(imported_fonts().count == 0 && count_files(fonts) == 0, "font import: gone after removal");
    // Removal unregisters it, so the same file imports again.
    error = nil;
    font = imported_font_import(picked, &error);
    check(font != nil, "font import: imports again after removal");
    if (font != nil)
        imported_font_remove(font, &error);
}

int main(void) {
    @autoreleasepool {
        test_hook_line();
        test_hook_arguments();
        test_hook_environment();
        test_hook_text();
        test_font_helpers();
        char template[] = "/tmp/app-extras.XXXXXX";
        if (mkdtemp(template) == NULL) {
            perror("mkdtemp");
            return 1;
        }
        NSURL *work = [NSURL fileURLWithPath:@(template) isDirectory:YES];
        test_font_import(work);
        [NSFileManager.defaultManager removeItemAtURL:work error:nil];
    }
    printf("%d checks, %d failed\n", checks, failures);
    return failures > 0 ? 1 : 0;
}
