//
//  SelfTest.m
//  Termios
//
//  Unattended self-test mode. It exists only in simulator builds and in
//  device builds made with TERMIOS_DEVICE_SELF_TEST=1 defined (see
//  docs/SELFTEST.md); other builds ignore the argument. It is inert unless
//  the app is launched with the argument --termios-self-test and
//  Library/SelfTest/script.sh exists in the app's data container; a launch
//  from the home screen passes no arguments. Library/SelfTest is never
//  mounted in the guest (Documents is, at /mnt/Termios), so a guest program
//  can neither plant the script nor read the results there.
//
//  When requested, the script is copied into the guest and, for this launch
//  only, the terminal session runs a wrapper instead of the launch command.
//  The wrapper runs the script on the session's terminal, records its combined
//  output and exit status in the guest, and then starts the usual login shell.
//  Files in Library/SelfTest/files are copied to the guest directory
//  /var/tmp/termios-selftest/files for the script to use. The results are
//  copied to Library/SelfTest:
//
//    started     the boot status and the host path of the guest directory
//    output.txt  the script's combined stdout and stderr
//    status      the script's exit status
//    done        written last: "status N", or "error ..." when the test
//                could not run
//    screens/    NAME.png for each file NAME the script creates in the
//                guest directory "shots": the app's windows at that moment
//
//  Nobody answers permission prompts in such a run, so the capabilities the
//  script needs at their default session level get the session grant that
//  "Allow for This Session" would give (SELF_TEST_GRANTS_TEXT below). Each
//  grant is logged, recorded in the activity list and listed in "started"
//  and in the script's output. Settings, safe mode and every other
//  capability are unchanged. The grants belong to the app's one session, so
//  any guest program running meanwhile has them too; they are cleared when
//  the script finishes.
//
//  For each file NAME the script creates in the guest directory "jobs",
//  holding "checked TEMPLATE" or "unchecked TEMPLATE", the app queues a job
//  for termios jobd as the Shortcuts action Queue Job does and answers in
//  jobs/NAME.result (serveJobRequests below). "unchecked" skips the
//  shortcuts.jobs permission, which an unattended run cannot turn on; the job
//  can still only name a template defined in the guest.
//
//  For each file NAME the script creates in the guest directory "app", the
//  app does one thing that needs the app's side and answers in
//  app/NAME.result (serveAppRequests below): "inbox-hook-off" and
//  "inbox-hook-on" turn Run the Inbox Hook off or on for this launch only (the
//  argument domain, as the launch command) and import a file named
//  selftest-NAME.txt into ~/Inbox as a file sent from another app;
//  "quick-actions" lists the Home Screen quick action types; "font-broken"
//  imports a file that is not a font as Import Font… does and says whether it
//  was refused and deleted.
//
//  While the script runs, its files are in the guest directory
//  /var/tmp/termios-selftest, which the host can read at the path given in
//  "started". With --termios-self-test-exit-after SECONDS, the app exits that
//  long after writing "done".
//

#import <UIKit/UIKit.h>
#import "SelfTest.h"
#import "Roots.h"
#import "UserPreferences.h"
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP)
#import "GuestPolicy.h"
#import "ShortcutsRun.h"
#define SELF_TEST_POLICY 1
#if !ISH_LINUX
#import "ImportedFonts.h"
#import "InboundFiles.h"
#define SELF_TEST_APP_REQUESTS 1
#endif
// The session grants of a self-test launch, as "capability target" text.
#define SELF_TEST_GRANTS_TEXT "clipboard.read, sensor, download 127.0.0.1"
#else
#define SELF_TEST_GRANTS_TEXT "none"
#endif
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/path.h"
#include "GuestRegularFile.h"

#if !ISH_LINUX && (TARGET_OS_SIMULATOR || defined(TERMIOS_DEVICE_SELF_TEST))

static NSString *const SelfTestArgument = @"--termios-self-test";
static NSString *const SelfTestExitArgument = @"--termios-self-test-exit-after";

#define GUEST_DIR "/var/tmp/termios-selftest"

// Runs as the terminal session. The status file doubles as a guard: a session
// started again in the same launch goes straight to the login shell.
static const char wrapper[] =
    "# Written by Termios in self-test mode.\n"
    "d=" GUEST_DIR "\n"
    "export HOME=/root USER=root LOGNAME=root SHELL=/bin/sh SELFTEST_DIR=$d\n"
    "export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin\n"
    "cd /root 2>/dev/null || cd /\n"
    "if [ ! -e $d/status ]; then\n"
    "    echo \"self-test: permissions granted until Termios quits: " SELF_TEST_GRANTS_TEXT "\"\n"
    "    echo \"self-test: running $d/script.sh on $(tty)\"\n"
    "    { sh $d/script.sh; echo $? > $d/status.new; } 2>&1 | tee $d/output.txt\n"
    "    mv $d/status.new $d/status\n"
    "    echo \"self-test: finished with status $(cat $d/status)\"\n"
    "fi\n"
    "[ -x /bin/login ] && exec /bin/login -f root\n"
    "exec /bin/sh -l\n";

static NSURL *resultsDirectory;
static NSURL *guestDirectory;
static dispatch_source_t pollTimer;

static void writeResult(NSString *name, NSString *text) {
    NSError *error = nil;
    if (![text writeToURL:[resultsDirectory URLByAppendingPathComponent:name]
               atomically:YES encoding:NSUTF8StringEncoding error:&error])
        NSLog(@"SELFTEST: cannot write %@: %@", name, error);
}

static void copyResult(NSString *name) {
    NSFileManager *manager = NSFileManager.defaultManager;
    NSURL *destination = [resultsDirectory URLByAppendingPathComponent:name];
    [manager removeItemAtURL:destination error:nil];
    NSError *error = nil;
    if (![manager copyItemAtURL:[guestDirectory URLByAppendingPathComponent:name] toURL:destination error:&error])
        NSLog(@"SELFTEST: cannot copy %@: %@", name, error);
}

static void finish(NSString *done) {
    NSLog(@"SELFTEST: done: %@", done);
    writeResult(@"done", [done stringByAppendingString:@"\n"]);

    NSArray<NSString *> *arguments = NSProcessInfo.processInfo.arguments;
    NSUInteger index = [arguments indexOfObject:SelfTestExitArgument];
    if (index == NSNotFound || index + 1 >= arguments.count)
        return;
    double seconds = arguments[index + 1].doubleValue;
    NSLog(@"SELFTEST: exiting in %.0f s", seconds);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (seconds * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        NSLog(@"SELFTEST: exiting");
        exit(0);
    });
}

// Writes a file through the guest filesystem, so the guest sees it with its
// metadata. Must be called with current set to a guest task. The files are
// the app's own: anything else at the path, a FIFO or a link, is replaced
// rather than waited on or written through (GuestRegularFile.h).
static int writeGuestFile(const char *path, const void *bytes, size_t length) {
    struct fd *fd = guest_regular_open_write(path, 0644, GUEST_FILE_REPLACE);
    if (IS_ERR(fd))
        return (int) PTR_ERR(fd);
    int err = 0;
    while (length > 0) {
        ssize_t n = fd->ops->write(fd, bytes, length > 65536 ? 65536 : length);
        if (n <= 0) {
            err = n < 0 ? (int) n : _EIO;
            break;
        }
        bytes = (const char *) bytes + n;
        length -= (size_t) n;
    }
    fd_close(fd);
    return err;
}

// Copies the regular files in Documents/SelfTest/files to GUEST_DIR/files.
static int installExtraFiles(void) {
    NSURL *source = [resultsDirectory URLByAppendingPathComponent:@"files" isDirectory:YES];
    NSArray<NSString *> *names = [NSFileManager.defaultManager contentsOfDirectoryAtPath:source.path error:nil];
    if (names.count == 0)
        return 0;
    generic_mkdirat(AT_PWD, GUEST_DIR "/files", 0755);
    for (NSString *name in names) {
        NSData *data = [NSData dataWithContentsOfURL:[source URLByAppendingPathComponent:name]];
        if (data == nil || [name hasPrefix:@"."] || [name containsString:@"/"])
            continue;
        NSString *path = [@GUEST_DIR "/files/" stringByAppendingString:name];
        int err = writeGuestFile(path.fileSystemRepresentation, data.bytes, data.length);
        if (err != 0)
            return err;
    }
    return 0;
}

static int installGuestFiles(NSData *script) {
    struct task *saved = current;
    lock(&pids_lock);
    current = pid_get_task(1);
    unlock(&pids_lock);
    if (current == NULL) {
        current = saved;
        return _ESRCH;
    }
    generic_mkdirat(AT_PWD, "/var", 0755);
    generic_mkdirat(AT_PWD, "/var/tmp", 01777);
    generic_mkdirat(AT_PWD, GUEST_DIR, 0755);
    generic_unlinkat(AT_PWD, GUEST_DIR "/status");
    generic_unlinkat(AT_PWD, GUEST_DIR "/status.new");
    generic_unlinkat(AT_PWD, GUEST_DIR "/output.txt");
    int err = writeGuestFile(GUEST_DIR "/script.sh", script.bytes, script.length);
    if (err == 0)
        err = writeGuestFile(GUEST_DIR "/run.sh", wrapper, sizeof(wrapper) - 1);
    if (err == 0)
        err = installExtraFiles();
    current = saved;
    return err;
}

// The session grants listed in SELF_TEST_GRANTS_TEXT. Returns false if one
// was refused.
static BOOL grantSelfTestPermissions(void) {
#ifdef SELF_TEST_POLICY
    BOOL granted = guest_policy_self_test_grant(GUEST_CAP_CLIPBOARD_READ, "");
    granted = guest_policy_self_test_grant(GUEST_CAP_SENSOR, "") && granted;
    granted = guest_policy_self_test_grant(GUEST_CAP_DOWNLOAD, "127.0.0.1") && granted;
    NSLog(@"SELFTEST: permissions granted until Termios quits: %s%s", SELF_TEST_GRANTS_TEXT,
            granted ? "" : " (one was refused)");
    return granted;
#else
    return YES;
#endif
}

// Replaces the launch command for this launch only. The argument domain is
// volatile, so nothing is saved to the user's preferences.
static BOOL overrideLaunchCommand(NSArray<NSString *> *command) {
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    @try {
        NSMutableDictionary *domain = [[defaults volatileDomainForName:NSArgumentDomain] mutableCopy] ?: [NSMutableDictionary new];
        domain[kPreferenceLaunchCommandKey] = command;
        [defaults removeVolatileDomainForName:NSArgumentDomain];
        [defaults setVolatileDomain:domain forName:NSArgumentDomain];
    } @catch (NSException *exception) {
        NSLog(@"SELFTEST: cannot set the argument domain: %@", exception);
    }
    if ([UserPreferences.shared.launchCommand isEqualToArray:command])
        return YES;
    // The registration domain is volatile too, but applies only when the user
    // has not changed the launch command.
    NSLog(@"SELFTEST: the argument domain did not apply; registering the command instead");
    [defaults registerDefaults:@{kPreferenceLaunchCommandKey: command}];
    return [UserPreferences.shared.launchCommand isEqualToArray:command];
}

// Draws the app's windows, including its alerts and sheets, but not system
// alerts or the keyboard, which belong to other processes.
static NSData *screenPNG(void) {
    UIWindowScene *scene = nil;
    for (UIScene *candidate in UIApplication.sharedApplication.connectedScenes) {
        if (![candidate isKindOfClass:UIWindowScene.class])
            continue;
        scene = (UIWindowScene *) candidate;
        if (candidate.activationState == UISceneActivationStateForegroundActive)
            break;
    }
    if (scene == nil)
        return nil;
    NSArray<UIWindow *> *windows = [scene.windows sortedArrayUsingComparator:^NSComparisonResult(UIWindow *a, UIWindow *b) {
        return a.windowLevel < b.windowLevel ? NSOrderedAscending :
                a.windowLevel > b.windowLevel ? NSOrderedDescending : NSOrderedSame;
    }];
    UIGraphicsImageRenderer *renderer = [[UIGraphicsImageRenderer alloc] initWithBounds:scene.coordinateSpace.bounds];
    return [renderer PNGDataWithActions:^(UIGraphicsImageRendererContext *context) {
        for (UIWindow *window in windows) {
            if (!window.hidden)
                [window drawViewHierarchyInRect:window.frame afterScreenUpdates:NO];
        }
    }];
}

static void captureRequestedScreens(void) {
    static NSMutableSet<NSString *> *captured;
    if (captured == nil)
        captured = [NSMutableSet new];
    NSArray<NSString *> *requests = [NSFileManager.defaultManager
            contentsOfDirectoryAtPath:[guestDirectory URLByAppendingPathComponent:@"shots"].path error:nil];
    for (NSString *name in [requests sortedArrayUsingSelector:@selector(compare:)]) {
        if ([name hasPrefix:@"."] || [captured containsObject:name])
            continue;
        [captured addObject:name];
        NSURL *screens = [resultsDirectory URLByAppendingPathComponent:@"screens" isDirectory:YES];
        [NSFileManager.defaultManager createDirectoryAtURL:screens withIntermediateDirectories:YES attributes:nil error:nil];
        NSData *png = screenPNG();
        if (![png writeToURL:[screens URLByAppendingPathComponent:[name stringByAppendingPathExtension:@"png"]] atomically:YES])
            NSLog(@"SELFTEST: cannot capture the screen for %@", name);
    }
}

#ifdef SELF_TEST_POLICY
// Writes GUEST_DIR/FOLDER/NAME.result through the guest filesystem, by way
// of a temporary name, so the script never reads half an answer.
static void writeGuestResult(NSString *folder, NSString *name, NSString *text) {
    struct task *saved = current;
    lock(&pids_lock);
    current = pid_get_task(1);
    unlock(&pids_lock);
    if (current == NULL) {
        current = saved;
        return;
    }
    NSString *path = [NSString stringWithFormat:@GUEST_DIR "/%@/%@.result", folder, name];
    NSString *temporary = [path stringByAppendingString:@".tmp"];
    NSData *data = [text dataUsingEncoding:NSUTF8StringEncoding];
    if (writeGuestFile(temporary.fileSystemRepresentation, data.bytes, data.length) == 0)
        generic_renameat(AT_PWD, temporary.fileSystemRepresentation, AT_PWD, path.fileSystemRepresentation);
    current = saved;
}

static void writeJobResult(NSString *name, NSString *text) {
    writeGuestResult(@"jobs", name, text);
}

// Queue Job requests: for each file NAME (letters, digits, - and _) that the
// script puts in GUEST_DIR/jobs, holding "checked TEMPLATE" or "unchecked
// TEMPLATE", the app queues a job as the Queue Job action does and answers
// in NAME.result: "queued ID running|waiting" or "error MESSAGE". checked
// goes through the shortcuts.jobs permission, which self-test mode leaves as
// it is (off); unchecked writes the job below that check.
static void serveJobRequests(void) {
    static NSMutableSet<NSString *> *served;
    if (served == nil)
        served = [NSMutableSet new];
    NSURL *directory = [guestDirectory URLByAppendingPathComponent:@"jobs" isDirectory:YES];
    NSArray<NSString *> *names = [NSFileManager.defaultManager contentsOfDirectoryAtPath:directory.path error:nil];
    NSCharacterSet *other = [[NSCharacterSet characterSetWithCharactersInString:
            @"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_"] invertedSet];
    for (NSString *name in [names sortedArrayUsingSelector:@selector(compare:)]) {
        if (name.length == 0 || name.length > 64 || [name rangeOfCharacterFromSet:other].location != NSNotFound ||
                [served containsObject:name])
            continue;
        [served addObject:name];
        NSString *text = [NSString stringWithContentsOfURL:[directory URLByAppendingPathComponent:name]
                                                  encoding:NSUTF8StringEncoding error:nil];
        NSArray<NSString *> *words = [[text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet]
                componentsSeparatedByString:@" "];
        if (words.count != 2 || !([words[0] isEqualToString:@"checked"] || [words[0] isEqualToString:@"unchecked"])) {
            writeJobResult(name, @"error the request is not \"checked TEMPLATE\" or \"unchecked TEMPLATE\"\n");
            continue;
        }
        TermiosJobRequest *request = [TermiosJobRequest new];
        request.templateName = words[1];
        request.origin = @"intent:Termios self-test";
        BOOL checked = [words[0] isEqualToString:@"checked"];
        NSLog(@"SELFTEST: Queue Job %@ (%@)", words[1], words[0]);
        termios_self_test_queue_job(request, checked, ^(TermiosJobQueued *queued, NSError *error) {
            NSString *answer = queued != nil ?
                    [NSString stringWithFormat:@"queued %@ %@\n", queued.jobID, queued.daemonRunning ? @"running" : @"waiting"] :
                    [NSString stringWithFormat:@"error %@\n", [error.localizedDescription
                            stringByReplacingOccurrencesOfString:@"\n" withString:@" "] ?: @"unknown"];
            dispatch_async(dispatch_get_main_queue(), ^{
                writeJobResult(name, answer);
            });
        });
    }
}
#endif

#ifdef SELF_TEST_APP_REQUESTS
// Sets a preference for this launch only, as overrideLaunchCommand does.
static void overridePreference(NSString *key, id value) {
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    @try {
        NSMutableDictionary *domain = [[defaults volatileDomainForName:NSArgumentDomain] mutableCopy] ?: [NSMutableDictionary new];
        domain[key] = value;
        [defaults removeVolatileDomainForName:NSArgumentDomain];
        [defaults setVolatileDomain:domain forName:NSArgumentDomain];
    } @catch (NSException *exception) {
        NSLog(@"SELFTEST: cannot set the argument domain: %@", exception);
    }
}

// A file in a new temporary folder, for an import that deletes it.
static NSURL *temporaryFile(NSString *name, NSString *text) {
    NSURL *folder = [NSFileManager.defaultManager.temporaryDirectory
            URLByAppendingPathComponent:[@"selftest-" stringByAppendingString:NSUUID.UUID.UUIDString] isDirectory:YES];
    [NSFileManager.defaultManager createDirectoryAtURL:folder withIntermediateDirectories:YES attributes:nil error:nil];
    NSURL *file = [folder URLByAppendingPathComponent:name];
    return [text writeToURL:file atomically:YES encoding:NSUTF8StringEncoding error:nil] ? file : nil;
}

static NSString *answerAppRequest(NSString *name) {
    if ([name isEqualToString:@"inbox-hook-off"] || [name isEqualToString:@"inbox-hook-on"]) {
        BOOL on = [name isEqualToString:@"inbox-hook-on"];
        overridePreference(@"Run Inbox Hook", @(on));
        if (UserPreferences.shared.runInboxHook != on)
            return @"error the setting could not be changed for this launch\n";
        NSURL *file = temporaryFile([NSString stringWithFormat:@"selftest-%@.txt", name], @"self-test\n");
        if (file == nil)
            return @"error the file could not be made\n";
        inbound_files_import_for_self_test(file);
        return [NSString stringWithFormat:@"importing %@ hook %@\n", file.lastPathComponent, on ? @"on" : @"off"];
    }
    if ([name isEqualToString:@"quick-actions"]) {
        NSMutableArray<NSString *> *types = [NSMutableArray array];
        for (UIApplicationShortcutItem *item in UIApplication.sharedApplication.shortcutItems)
            [types addObject:item.type];
        return [NSString stringWithFormat:@"%@\n", [types componentsJoinedByString:@" "]];
    }
    if ([name isEqualToString:@"font-broken"]) {
        NSURL *file = temporaryFile(@"selftest-broken.ttf", @"this is not a font\n");
        if (file == nil)
            return @"error the file could not be made\n";
        NSUInteger before = imported_fonts().count;
        NSError *error = nil;
        TermiosImportedFont *font = imported_font_import(file, &error);
        [NSFileManager.defaultManager removeItemAtURL:file.URLByDeletingLastPathComponent error:nil];
        BOOL left = NO;
        for (NSString *kept in [NSFileManager.defaultManager contentsOfDirectoryAtPath:imported_fonts_directory().path
                                                                                  error:nil])
            left = left || [kept hasPrefix:@"selftest-broken"];
        if (font != nil) {
            imported_font_remove(font, nil);
            return @"imported\n";
        }
        return [NSString stringWithFormat:@"refused %@ %@: %@\n", left ? @"kept" : @"deleted",
                imported_fonts().count == before ? @"unlisted" : @"listed",
                [error.localizedDescription stringByReplacingOccurrencesOfString:@"\n" withString:@" "]];
    }
    return @"error unknown request\n";
}

// App requests: see the comment at the top.
static void serveAppRequests(void) {
    static NSMutableSet<NSString *> *served;
    if (served == nil)
        served = [NSMutableSet new];
    NSURL *directory = [guestDirectory URLByAppendingPathComponent:@"app" isDirectory:YES];
    NSArray<NSString *> *names = [NSFileManager.defaultManager contentsOfDirectoryAtPath:directory.path error:nil];
    for (NSString *name in [names sortedArrayUsingSelector:@selector(compare:)]) {
        if (![@[@"inbox-hook-off", @"inbox-hook-on", @"quick-actions", @"font-broken"] containsObject:name] ||
                [served containsObject:name])
            continue;
        [served addObject:name];
        NSString *answer = answerAppRequest(name);
        NSLog(@"SELFTEST: app request %@: %@", name, answer);
        writeGuestResult(@"app", name, answer);
    }
}
#endif

static void checkForStatus(void) {
    captureRequestedScreens();
#ifdef SELF_TEST_POLICY
    serveJobRequests();
#endif
#ifdef SELF_TEST_APP_REQUESTS
    serveAppRequests();
#endif
    NSURL *status = [guestDirectory URLByAppendingPathComponent:@"status"];
    if (![NSFileManager.defaultManager fileExistsAtPath:status.path])
        return;
    dispatch_source_cancel(pollTimer);
    pollTimer = nil;
#ifdef SELF_TEST_POLICY
    guest_policy_clear_session();
    NSLog(@"SELFTEST: the script finished; session grants cleared");
#endif
    copyResult(@"output.txt");
    copyResult(@"status");
    NSString *code = [NSString stringWithContentsOfURL:status encoding:NSUTF8StringEncoding error:nil];
    code = [code stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    finish([NSString stringWithFormat:@"status %@", code.length > 0 ? code : @"unknown"]);
}

void SelfTestStartIfRequested(int bootError) {
    if (![NSProcessInfo.processInfo.arguments containsObject:SelfTestArgument])
        return;
    NSURL *library = [NSFileManager.defaultManager URLsForDirectory:NSLibraryDirectory
                                                          inDomains:NSUserDomainMask].firstObject;
    NSURL *directory = [library URLByAppendingPathComponent:@"SelfTest" isDirectory:YES];
    NSData *script = [NSData dataWithContentsOfURL:[directory URLByAppendingPathComponent:@"script.sh"]];
    if (script == nil) {
        NSLog(@"SELFTEST: requested, but %@ has no script.sh", directory.path);
        return;
    }
    resultsDirectory = directory;
    for (NSString *name in @[@"started", @"output.txt", @"status", @"done", @"screens"])
        [NSFileManager.defaultManager removeItemAtURL:[directory URLByAppendingPathComponent:name] error:nil];

    NSURL *root = [Roots.instance rootUrl:Roots.instance.defaultRoot];
    guestDirectory = [[root URLByAppendingPathComponent:@"data"] URLByAppendingPathComponent:@GUEST_DIR];
    writeResult(@"started", [NSString stringWithFormat:@"boot %d\nguest-dir %@\n", bootError, guestDirectory.path]);
    NSLog(@"SELFTEST: started, boot %d, guest directory %@", bootError, guestDirectory.path);
    if (bootError != 0) {
        finish([NSString stringWithFormat:@"error boot %d", bootError]);
        return;
    }
    int err = installGuestFiles(script);
    if (err != 0) {
        finish([NSString stringWithFormat:@"error installing the script in the guest: %d", err]);
        return;
    }
    if (!grantSelfTestPermissions()) {
        finish(@"error a permission for the unattended run could not be granted");
        return;
    }
    writeResult(@"started", [NSString stringWithFormat:@"boot %d\nguest-dir %@\ngrants %s\n", bootError,
            guestDirectory.path, SELF_TEST_GRANTS_TEXT]);
    if (!overrideLaunchCommand(@[@"/bin/sh", @GUEST_DIR "/run.sh"])) {
        finish(@"error the launch command could not be replaced");
        return;
    }

    pollTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_timer(pollTimer, DISPATCH_TIME_NOW, NSEC_PER_SEC / 2, NSEC_PER_SEC / 10);
    dispatch_source_set_event_handler(pollTimer, ^{
        checkForStatus();
    });
    dispatch_resume(pollTimer);
}

#else

void SelfTestStartIfRequested(int bootError) {
#if !ISH_LINUX
    if ([NSProcessInfo.processInfo.arguments containsObject:@"--termios-self-test"])
        NSLog(@"SELFTEST: this build has no self-test mode; the argument is ignored");
#endif
}

#endif
