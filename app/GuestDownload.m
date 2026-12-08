// termios download: fetches a URL with a background URL session, which iOS
// keeps running while Termios is suspended and even after it is terminated.
// A command that is still waiting copies the file into the guest when it
// finishes; otherwise the file waits in the app's storage, a notification
// says it is ready, and `termios download --collect ID FILE` copies it in.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <UserNotifications/UserNotifications.h>
#include <stdio.h>
#include <string.h>
#import "GuestCommandsSupport.h"
#import "GuestPolicy.h"
#import "GuestCommands.h"

#define DOWNLOAD_SESSION_SUFFIX @".guest-downloads"
#define DOWNLOAD_KEEP_SECONDS (7 * 24 * 3600)
#define DOWNLOAD_SIZE_LIMIT ((int64_t) 2 << 30)
#define DOWNLOAD_RUNNING_LIMIT 8

// Job records live in Library/Application Support so they survive a restart:
// {id: {url, state, error, bytes, started, finished, final_url}}. A job's
// file is always the directory plus its id, so a container path that changes
// with an update or a re-sign does not lose it. Main thread only.
static NSMutableDictionary<NSString *, NSMutableDictionary *> *download_jobs;
static NSMutableDictionary<NSString *, dispatch_semaphore_t> *download_waiters;
static void (^background_completion)(void);

static NSString *download_directory(void) {
    NSString *support = [NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES)
            firstObject];
    NSString *directory = [support stringByAppendingPathComponent:@"TermiosDownloads"];
    [NSFileManager.defaultManager createDirectoryAtPath:directory withIntermediateDirectories:YES attributes:nil
                                                  error:nil];
    // Downloads waiting to be collected are not worth a place in backups.
    [[NSURL fileURLWithPath:directory isDirectory:YES] setResourceValue:@YES forKey:NSURLIsExcludedFromBackupKey
                                                                  error:nil];
    return directory;
}

static NSString *job_file(NSString *identifier) {
    return [download_directory() stringByAppendingPathComponent:identifier];
}

static NSString *jobs_file(void) {
    return [download_directory() stringByAppendingPathComponent:@"jobs.plist"];
}

static void save_jobs(void) {
    [download_jobs writeToFile:jobs_file() atomically:YES];
}

static void load_jobs(void) {
    if (download_jobs != nil)
        return;
    download_jobs = [NSMutableDictionary dictionary];
    download_waiters = [NSMutableDictionary dictionary];
    NSDictionary *saved = [NSDictionary dictionaryWithContentsOfFile:jobs_file()];
    NSDate *cutoff = [NSDate dateWithTimeIntervalSinceNow:-DOWNLOAD_KEEP_SECONDS];
    for (NSString *key in saved) {
        NSMutableDictionary *job = [saved[key] mutableCopy];
        // Old downloads, finished or stuck, are removed with their files.
        NSDate *when = job[@"finished"] ?: job[@"started"];
        if (![when isKindOfClass:NSDate.class] || [when compare:cutoff] == NSOrderedAscending) {
            [NSFileManager.defaultManager removeItemAtPath:job_file(key) error:nil];
            continue;
        }
        [job removeObjectForKey:@"file"];
        download_jobs[key] = job;
    }
    // Files no record mentions (a job forgotten while its transfer ran).
    for (NSString *entry in [NSFileManager.defaultManager contentsOfDirectoryAtPath:download_directory() error:nil]) {
        if (![entry isEqualToString:@"jobs.plist"] && download_jobs[entry] == nil)
            [NSFileManager.defaultManager removeItemAtPath:job_file(entry) error:nil];
    }
    save_jobs();
}

@interface TermiosDownloads : NSObject <NSURLSessionDownloadDelegate>
@property NSURLSession *session;
@end

static TermiosDownloads *downloads;

static NSString *redirect_refusal(NSURL *url) {
    return [NSString stringWithFormat:@"redirected to %@, which needs permission first; download that URL itself",
            url.host ?: @"another host"];
}

static void finish_job(NSString *identifier, NSString *state, NSString *error) {
    NSMutableDictionary *job = identifier != nil ? download_jobs[identifier] : nil;
    if (job == nil || ![job[@"state"] isEqual:@"running"])
        return;
    job[@"state"] = state;
    job[@"finished"] = NSDate.date;
    if (error != nil)
        job[@"error"] = error;
    save_jobs();
    dispatch_semaphore_t waiter = download_waiters[identifier];
    if (waiter != nil) {
        [download_waiters removeObjectForKey:identifier];
        dispatch_semaphore_signal(waiter);
        return;
    }
    // Nobody is waiting: tell the user where to collect it.
    UNMutableNotificationContent *content = [UNMutableNotificationContent new];
    content.title = [state isEqualToString:@"done"] ? @"Download finished" : @"Download failed";
    content.subtitle = @"From a Linux program";
    content.body = [state isEqualToString:@"done"] ?
            [NSString stringWithFormat:@"termios download --collect %@ FILE", identifier] :
            (error ?: @"The download failed.");
    [UNUserNotificationCenter.currentNotificationCenter addNotificationRequest:
            [UNNotificationRequest requestWithIdentifier:identifier content:content trigger:nil]
                                                       withCompletionHandler:nil];
}

@implementation TermiosDownloads

// Transfers larger than the limit are cancelled as soon as they pass it.
- (void)URLSession:(NSURLSession *)session downloadTask:(NSURLSessionDownloadTask *)task
        didWriteData:(int64_t)written totalBytesWritten:(int64_t)total totalBytesExpectedToWrite:(int64_t)expected {
    if (total > DOWNLOAD_SIZE_LIMIT || expected > DOWNLOAD_SIZE_LIMIT) {
        NSString *identifier = task.taskDescription;
        [task cancel];
        dispatch_async(dispatch_get_main_queue(), ^{
            finish_job(identifier, @"failed", @"larger than 2 GiB");
        });
    }
}

- (void)URLSession:(NSURLSession *)session downloadTask:(NSURLSessionDownloadTask *)task
        didFinishDownloadingToURL:(NSURL *)location {
    // The file at location is removed when this method returns.
    NSString *identifier = task.taskDescription;
    if (identifier.length == 0)
        return;
    NSString *destination = job_file(identifier);
    [NSFileManager.defaultManager removeItemAtPath:destination error:nil];
    NSError *error = nil;
    bool moved = [NSFileManager.defaultManager moveItemAtURL:location toURL:[NSURL fileURLWithPath:destination]
                                                       error:&error];
    NSInteger status = [task.response isKindOfClass:NSHTTPURLResponse.class] ?
            ((NSHTTPURLResponse *) task.response).statusCode : 0;
    // Background sessions follow redirects without asking; the final URL is
    // recorded so the host that actually answered can be checked.
    NSString *final_url = task.response.URL.absoluteString;
    bool redirect_allowed = final_url == nil || guest_policy_download_redirect_allowed(
            task.originalRequest.URL.absoluteString.UTF8String, final_url.UTF8String);
    dispatch_async(dispatch_get_main_queue(), ^{
        NSMutableDictionary *job = download_jobs[identifier];
        if (job == nil || ![job[@"state"] isEqual:@"running"]) {
            // Forgotten, or already failed: the file has no owner.
            [NSFileManager.defaultManager removeItemAtPath:destination error:nil];
            return;
        }
        job[@"status"] = @(status);
        job[@"bytes"] = @(task.countOfBytesReceived);
        if (final_url != nil)
            job[@"final_url"] = final_url;
        if (!moved)
            finish_job(identifier, @"failed", error.localizedDescription);
        else if (!redirect_allowed)
            finish_job(identifier, @"failed", redirect_refusal(task.response.URL));
        else if (status >= 400)
            finish_job(identifier, @"failed", [NSString stringWithFormat:@"HTTP status %ld", (long) status]);
        else
            finish_job(identifier, @"done", nil);
    });
}

// A redirect is followed only to the approved host or one the policy allows
// now; anything that would ask, or is refused, fails the download. Called for
// transfers while Termios runs; didFinishDownloadingToURL checks the final URL
// of the others.
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task
        willPerformHTTPRedirection:(NSHTTPURLResponse *)response newRequest:(NSURLRequest *)request
        completionHandler:(void (^)(NSURLRequest *))completionHandler {
    NSString *from = task.originalRequest.URL.absoluteString, *to = request.URL.absoluteString;
    if (guest_policy_download_redirect_allowed(from.UTF8String, to.UTF8String)) {
        completionHandler(request);
        return;
    }
    // Failed first, so the redirect response that completes the task next
    // finds the job finished and is discarded.
    NSString *identifier = task.taskDescription, *message = redirect_refusal(request.URL);
    dispatch_async(dispatch_get_main_queue(), ^{
        finish_job(identifier, @"failed", message);
    });
    completionHandler(nil);
}

- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)error {
    if (error == nil)
        return;
    NSString *identifier = task.taskDescription;
    NSString *message = error.localizedDescription;
    dispatch_async(dispatch_get_main_queue(), ^{
        finish_job(identifier, @"failed", message);
    });
}

- (void)URLSessionDidFinishEventsForBackgroundURLSession:(NSURLSession *)session {
    dispatch_async(dispatch_get_main_queue(), ^{
        void (^completion)(void) = background_completion;
        background_completion = nil;
        if (completion != nil)
            completion();
    });
}

@end

// Main thread. Creating the session with the same identifier reconnects to
// transfers that ran while the app was not running.
static void start_downloads(void) {
    load_jobs();
    if (downloads != nil)
        return;
    downloads = [TermiosDownloads new];
    NSString *identifier = [NSBundle.mainBundle.bundleIdentifier ?: @"termios"
            stringByAppendingString:DOWNLOAD_SESSION_SUFFIX];
    NSURLSessionConfiguration *configuration = [NSURLSessionConfiguration backgroundSessionConfigurationWithIdentifier:identifier];
    configuration.sessionSendsLaunchEvents = YES;
    // No cookies, credentials or cache carried from one guest download to the
    // next.
    configuration.HTTPCookieStorage = nil;
    configuration.HTTPShouldSetCookies = NO;
    configuration.URLCredentialStorage = nil;
    configuration.URLCache = nil;
    downloads.session = [NSURLSession sessionWithConfiguration:configuration delegate:downloads delegateQueue:nil];
    // Jobs still marked running whose transfer no longer exists (a force
    // quit cancels transfers) are marked failed.
    [downloads.session getTasksWithCompletionHandler:^(NSArray *data, NSArray *uploads, NSArray *tasks) {
        NSMutableSet *alive = [NSMutableSet set];
        for (NSURLSessionTask *task in tasks)
            if (task.taskDescription != nil)
                [alive addObject:task.taskDescription];
        dispatch_async(dispatch_get_main_queue(), ^{
            for (NSString *key in download_jobs.allKeys) {
                if ([download_jobs[key][@"state"] isEqual:@"running"] && ![alive containsObject:key] &&
                        download_waiters[key] == nil)
                    finish_job(key, @"failed", @"the transfer was lost (Termios was force-quit or ended)");
            }
        });
    }];
}

static void cancel_task(NSString *identifier) {
    [downloads.session getTasksWithCompletionHandler:^(NSArray *data, NSArray *uploads, NSArray *tasks) {
        for (NSURLSessionTask *task in tasks)
            if ([task.taskDescription isEqualToString:identifier])
                [task cancel];
    }];
}

BOOL guest_downloads_handle_events(NSString *identifier, void (^completion)(void)) {
    if (![identifier hasSuffix:DOWNLOAD_SESSION_SUFFIX])
        return NO;
    // One completion at a time: an earlier one still stored is called now.
    void (^previous)(void) = background_completion;
    background_completion = completion;
    if (previous != nil)
        previous();
    start_downloads();
    return YES;
}

static void download_usage(int fd, const char *name) {
    guest_printf(fd, "usage: %s [-o FILE] [-T SECONDS] URL\n"
            "       %s --collect ID FILE | --list | --forget ID\n", name, name);
}

int guest_download_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        download_usage(stdout_fd, name);
        guest_printf(stdout_fd, "Downloads URL in the background; it continues while Termios is suspended. Without\n"
                "-T the command waits until the download ends.\n");
        return 0;
    }
    // Long options: --collect ID FILE, --list, --forget ID.
    if (argc >= 2 && (strcmp(argv[1], "--list") == 0 || strcmp(argv[1], "--collect") == 0 ||
            strcmp(argv[1], "--forget") == 0)) {
        bool list = strcmp(argv[1], "--list") == 0, collect = strcmp(argv[1], "--collect") == 0;
        if ((list && argc != 2) || (collect && argc != 4) || (!list && !collect && argc != 3)) {
            download_usage(stderr_fd, name);
            return GUEST_EXIT_USAGE;
        }
        NSString *identifier = list ? nil : guest_string(argv[2]);
        __block NSDictionary *jobs = nil;
        __block NSDictionary *job = nil;
        __block NSString *file = nil;
        guest_on_main(5, ^{
            start_downloads();
            jobs = [[NSDictionary alloc] initWithDictionary:download_jobs copyItems:YES];
            job = identifier != nil ? jobs[identifier] : nil;
            file = identifier != nil ? job_file(identifier) : nil;
            if (!list && !collect && job != nil) {
                if ([job[@"state"] isEqual:@"running"])
                    cancel_task(identifier);
                [NSFileManager.defaultManager removeItemAtPath:file error:nil];
                [download_jobs removeObjectForKey:identifier];
                save_jobs();
            }
        });
        if (list) {
            NSMutableArray *out = [NSMutableArray array];
            for (NSString *key in jobs)
                [out addObject:@{@"id": key, @"url": jobs[key][@"url"] ?: @"", @"state": jobs[key][@"state"] ?: @"",
                        @"bytes": jobs[key][@"bytes"] ?: @0, @"error": jobs[key][@"error"] ?: [NSNull null],
                        @"final_url": jobs[key][@"final_url"] ?: [NSNull null]}];
            guest_print_json(stdout_fd, @{@"downloads": out});
            return 0;
        }
        if (job == nil) {
            guest_printf(stderr_fd, "%s: no download with id %s\n", name, argv[2]);
            return 1;
        }
        if (!collect) {
            guest_print_json(stdout_fd, @{@"forgotten": identifier});
            return 0;
        }
        if (![job[@"state"] isEqual:@"done"]) {
            guest_printf(stderr_fd, "%s: download %s is %s\n", name, argv[2], [job[@"state"] UTF8String] ?: "unknown");
            return 1;
        }
        NSString *error = nil;
        if (!guest_copy_into_guest([NSURL fileURLWithPath:file], argv[3], &error)) {
            guest_printf(stderr_fd, "%s: %s\n", name, error.UTF8String);
            return 1;
        }
        guest_print_json(stdout_fd, @{@"id": identifier, @"file": guest_string(argv[3]), @"bytes": job[@"bytes"] ?: @0});
        return 0;
    }

    __block const char *output = NULL;
    __block double timeout = 0;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "o:T:", ^bool(char option, const char *value) {
        if (option == 'o')
            output = value;
        return option != 'T' || guest_parse_timeout(value, &timeout);
    }, positional);
    // Asks for download by host; the canonical URL the consent showed is the
    // one transferred.
    NSURL *url = nil;
    int denied = count == 1 ? guest_policy_check_download_url(stderr_fd, name, positional[0], &url) : 0;
    if (denied)
        return denied;
    NSString *scheme = url.scheme.lowercaseString;
    if (url == nil || url.host.length == 0 || !([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"])) {
        download_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    NSString *file = output != NULL ? guest_string(output) :
            (url.lastPathComponent.length > 0 && ![url.lastPathComponent isEqualToString:@"/"] ?
                    url.lastPathComponent : @"download");
    // A name taken from the URL never replaces an existing file (it could be
    // .profile in the home directory); -o is an explicit choice.
    if (output == NULL && guest_exists(file.UTF8String)) {
        guest_printf(stderr_fd, "%s: %s already exists; name the output with -o\n", name, file.UTF8String);
        return GUEST_EXIT_USAGE;
    }
    NSString *identifier = NSUUID.UUID.UUIDString.lowercaseString;
    dispatch_semaphore_t finished = dispatch_semaphore_create(0);
    __block BOOL busy = NO;
    guest_on_main(5, ^{
        start_downloads();
        NSUInteger running = 0;
        for (NSDictionary *job in download_jobs.allValues)
            if ([job[@"state"] isEqual:@"running"])
                running++;
        if (running >= DOWNLOAD_RUNNING_LIMIT) {
            busy = YES;
            return;
        }
        download_jobs[identifier] = [@{@"url": url.absoluteString, @"state": @"running", @"started": NSDate.date}
                mutableCopy];
        download_waiters[identifier] = finished;
        save_jobs();
        NSURLSessionDownloadTask *task = [downloads.session downloadTaskWithURL:url];
        task.taskDescription = identifier;
        [task resume];
    });
    if (busy) {
        guest_printf(stderr_fd, "%s: %d downloads are already running; wait or --forget one\n", name,
                DOWNLOAD_RUNNING_LIMIT);
        return 1;
    }
    if (!guest_wait(finished, timeout)) {
        // Still running: it continues in the background.
        guest_on_main(5, ^{
            [download_waiters removeObjectForKey:identifier];
        });
        guest_print_json(stdout_fd, @{@"id": identifier, @"state": @"running", @"url": url.absoluteString,
                @"collect": [NSString stringWithFormat:@"termios download --collect %@ FILE", identifier]});
        return guest_cancelled() ? 1 : GUEST_EXIT_TIMEOUT;
    }
    __block NSDictionary *job = nil;
    guest_on_main(5, ^{
        job = [download_jobs[identifier] copy];
    });
    if (![job[@"state"] isEqual:@"done"]) {
        guest_printf(stderr_fd, "%s: %s\n", name, [job[@"error"] UTF8String] ?: "the download failed");
        return 1;
    }
    __block NSString *stored = nil;
    guest_on_main(5, ^{
        stored = job_file(identifier);
    });
    NSString *error = nil;
    // The guest's own bytes for -o, so a name that is not UTF-8 is kept.
    if (!guest_copy_into_guest([NSURL fileURLWithPath:stored], output != NULL ? output : file.UTF8String, &error)) {
        guest_printf(stderr_fd, "%s: %s (the download is kept as %s)\n", name, error.UTF8String, identifier.UTF8String);
        return 1;
    }
    guest_on_main(5, ^{
        [NSFileManager.defaultManager removeItemAtPath:stored error:nil];
        [download_jobs removeObjectForKey:identifier];
        save_jobs();
    });
    guest_print_json(stdout_fd, @{@"id": identifier, @"file": file, @"bytes": job[@"bytes"] ?: @0,
            @"status": job[@"status"] ?: [NSNull null], @"final_url": job[@"final_url"] ?: [NSNull null]});
    return 0;
}

#endif
