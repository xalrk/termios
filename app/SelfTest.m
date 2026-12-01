//
//  SelfTest.m
//  TermiOS
//
//  Unattended self-test mode. It is inert unless the app is launched with the
//  argument --termios-self-test and Documents/SelfTest/script.sh exists in the
//  app's data container; a launch from the home screen passes no arguments.
//
//  When requested, the script is copied into the guest and, for this launch
//  only, the terminal session runs a wrapper instead of the launch command.
//  The wrapper runs the script on the session's terminal, records its combined
//  output and exit status in the guest, and then starts the usual login shell.
//  Files in Documents/SelfTest/files are copied to the guest directory
//  /var/tmp/termios-selftest/files for the script to use. The results are
//  copied to Documents/SelfTest:
//
//    started     the boot status and the host path of the guest directory
//    output.txt  the script's combined stdout and stderr
//    status      the script's exit status
//    done        written last: "status N", or "error ..." when the test
//                could not run
//    screens/    NAME.png for each file NAME the script creates in the
//                guest directory "shots": the app's windows at that moment
//
//  While the script runs, its files are in the guest directory
//  /var/tmp/termios-selftest, which the host can read at the path given in
//  "started". With --termios-self-test-exit-after SECONDS, the app exits that
//  long after writing "done".
//

#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>
#import "SelfTest.h"
#import "Roots.h"
#import "UserPreferences.h"
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "fs/fd.h"
#include "fs/path.h"

#if !ISH_LINUX

static NSString *const SelfTestArgument = @"--termios-self-test";
static NSString *const SelfTestExitArgument = @"--termios-self-test-exit-after";

#define GUEST_DIR "/var/tmp/termios-selftest"

// Runs as the terminal session. The status file doubles as a guard: a session
// started again in the same launch goes straight to the login shell.
static const char wrapper[] =
    "# Written by TermiOS in self-test mode.\n"
    "d=" GUEST_DIR "\n"
    "export HOME=/root USER=root LOGNAME=root SHELL=/bin/sh SELFTEST_DIR=$d\n"
    "export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin\n"
    "cd /root 2>/dev/null || cd /\n"
    "if [ ! -e $d/status ]; then\n"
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
// metadata. Must be called with current set to a guest task.
static int writeGuestFile(const char *path, const void *bytes, size_t length) {
    struct fd *fd = generic_open(path, O_WRONLY_ | O_CREAT_ | O_TRUNC_, 0644);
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

// Whether a web view that is in no window loads a page and answers
// callAsyncJavaScript, with timings, in offscreen-webview.txt.
@interface SelfTestOffscreenPage : NSObject <WKNavigationDelegate>
@property WKWebView *webView;
@property CFTimeInterval started;
@property BOOL finished;
@end

@implementation SelfTestOffscreenPage

- (void)start {
    self.webView = [[WKWebView alloc] initWithFrame:CGRectMake(0, 0, 390, 844)
                                      configuration:[WKWebViewConfiguration new]];
    self.webView.navigationDelegate = self;
    self.started = CACurrentMediaTime();
    [self.webView loadHTMLString:@"<!doctype html><title>offscreen</title><p>offscreen page</p>" baseURL:nil];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        [self report:[NSString stringWithFormat:@"no result within 30 s (loading %d)", self.webView.isLoading]];
    });
}

- (void)webView:(WKWebView *)webView didFinishNavigation:(WKNavigation *)navigation {
    CFTimeInterval loaded = CACurrentMediaTime() - self.started;
    [webView callAsyncJavaScript:@"return await new Promise(r => setTimeout(() => r(6 * 7), 100));"
                       arguments:@{} inFrame:nil inContentWorld:WKContentWorld.pageWorld
               completionHandler:^(id result, NSError *error) {
        [self report:[NSString stringWithFormat:@"loaded after %.3f s; callAsyncJavaScript result %@ error %@ after %.3f s",
                loaded, result, error.localizedDescription, CACurrentMediaTime() - self.started]];
    }];
}

- (void)webView:(WKWebView *)webView didFailNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    [self report:[NSString stringWithFormat:@"load failed: %@", error.localizedDescription]];
}

- (void)report:(NSString *)text {
    if (self.finished)
        return;
    self.finished = YES;
    NSLog(@"SELFTEST: offscreen web view: %@", text);
    writeResult(@"offscreen-webview.txt", [text stringByAppendingString:@"\n"]);
}

@end

static SelfTestOffscreenPage *offscreenPage;

static void checkForStatus(void) {
    captureRequestedScreens();
    NSURL *status = [guestDirectory URLByAppendingPathComponent:@"status"];
    if (![NSFileManager.defaultManager fileExistsAtPath:status.path])
        return;
    dispatch_source_cancel(pollTimer);
    pollTimer = nil;
    copyResult(@"output.txt");
    copyResult(@"status");
    NSString *code = [NSString stringWithContentsOfURL:status encoding:NSUTF8StringEncoding error:nil];
    code = [code stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet];
    finish([NSString stringWithFormat:@"status %@", code.length > 0 ? code : @"unknown"]);
}

void SelfTestStartIfRequested(int bootError) {
    if (![NSProcessInfo.processInfo.arguments containsObject:SelfTestArgument])
        return;
    NSURL *documents = [NSFileManager.defaultManager URLsForDirectory:NSDocumentDirectory
                                                            inDomains:NSUserDomainMask].firstObject;
    NSURL *directory = [documents URLByAppendingPathComponent:@"SelfTest" isDirectory:YES];
    NSData *script = [NSData dataWithContentsOfURL:[directory URLByAppendingPathComponent:@"script.sh"]];
    if (script == nil) {
        NSLog(@"SELFTEST: requested, but %@ has no script.sh", directory.path);
        return;
    }
    resultsDirectory = directory;
    for (NSString *name in @[@"started", @"output.txt", @"status", @"done", @"screens", @"offscreen-webview.txt"])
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
    if (!overrideLaunchCommand(@[@"/bin/sh", @GUEST_DIR "/run.sh"])) {
        finish(@"error the launch command could not be replaced");
        return;
    }

    offscreenPage = [SelfTestOffscreenPage new];
    [offscreenPage start];

    pollTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_timer(pollTimer, DISPATCH_TIME_NOW, NSEC_PER_SEC / 2, NSEC_PER_SEC / 10);
    dispatch_source_set_event_handler(pollTimer, ^{
        checkForStatus();
    });
    dispatch_resume(pollTimer);
}

#else

void SelfTestStartIfRequested(int bootError) {
}

#endif
