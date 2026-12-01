// termios download: fetches a URL with a background URL session, which iOS
// keeps running while TermiOS is suspended and even after it is terminated.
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
#import "GuestCommands.h"

#define DOWNLOAD_SESSION_SUFFIX @".guest-downloads"
#define DOWNLOAD_KEEP_SECONDS (7 * 24 * 3600)

// Job records live in Library/Application Support so they survive a restart:
// {id: {url, state, error, file, bytes, finished}}. Main thread only.
static NSMutableDictionary<NSString *, NSMutableDictionary *> *download_jobs;
static NSMutableDictionary<NSString *, dispatch_semaphore_t> *download_waiters;
static void (^background_completion)(void);

static NSString *download_directory(void) {
    NSString *support = [NSSearchPathForDirectoriesInDomains(NSApplicationSupportDirectory, NSUserDomainMask, YES)
            firstObject];
    NSString *directory = [support stringByAppendingPathComponent:@"TermiOSDownloads"];
    [NSFileManager.defaultManager createDirectoryAtPath:directory withIntermediateDirectories:YES attributes:nil
                                                  error:nil];
    return directory;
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
        // Old finished downloads are removed with their files.
        NSDate *finished = job[@"finished"];
        if ([finished isKindOfClass:NSDate.class] && [finished compare:cutoff] == NSOrderedAscending) {
            if (job[@"file"] != nil)
                [NSFileManager.defaultManager removeItemAtPath:job[@"file"] error:nil];
            continue;
        }
        download_jobs[key] = job;
    }
}

@interface TermiosDownloads : NSObject <NSURLSessionDownloadDelegate>
@property NSURLSession *session;
@end

static TermiosDownloads *downloads;

static void finish_job(NSString *identifier, NSString *state, NSString *error) {
    NSMutableDictionary *job = download_jobs[identifier];
    if (job == nil)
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

- (void)URLSession:(NSURLSession *)session downloadTask:(NSURLSessionDownloadTask *)task
        didFinishDownloadingToURL:(NSURL *)location {
    // The file at location is removed when this method returns.
    NSString *identifier = task.taskDescription;
    NSString *destination = [download_directory() stringByAppendingPathComponent:identifier ?: NSUUID.UUID.UUIDString];
    [NSFileManager.defaultManager removeItemAtPath:destination error:nil];
    NSError *error = nil;
    bool moved = [NSFileManager.defaultManager moveItemAtURL:location toURL:[NSURL fileURLWithPath:destination]
                                                       error:&error];
    NSInteger status = [task.response isKindOfClass:NSHTTPURLResponse.class] ?
            ((NSHTTPURLResponse *) task.response).statusCode : 0;
    dispatch_async(dispatch_get_main_queue(), ^{
        NSMutableDictionary *job = download_jobs[identifier];
        if (job == nil)
            return;
        job[@"file"] = destination;
        job[@"status"] = @(status);
        job[@"bytes"] = @(task.countOfBytesReceived);
        if (!moved)
            finish_job(identifier, @"failed", error.localizedDescription);
        else if (status >= 400)
            finish_job(identifier, @"failed", [NSString stringWithFormat:@"HTTP status %ld", (long) status]);
        else
            finish_job(identifier, @"done", nil);
    });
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
    downloads.session = [NSURLSession sessionWithConfiguration:configuration delegate:downloads delegateQueue:nil];
}

BOOL guest_downloads_handle_events(NSString *identifier, void (^completion)(void)) {
    if (![identifier hasSuffix:DOWNLOAD_SESSION_SUFFIX])
        return NO;
    background_completion = completion;
    start_downloads();
    return YES;
}

static void download_usage(int fd, const char *name) {
    dprintf(fd, "usage: %s [-o FILE] [-T SECONDS] URL\n"
            "       %s --collect ID FILE | --list | --forget ID\n", name, name);
}

int guest_download_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        download_usage(stdout_fd, name);
        dprintf(stdout_fd, "Downloads URL in the background; it continues while TermiOS is suspended. Without\n"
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
        guest_on_main(5, ^{
            start_downloads();
            jobs = [[NSDictionary alloc] initWithDictionary:download_jobs copyItems:YES];
            job = identifier != nil ? jobs[identifier] : nil;
            if (!list && !collect && job != nil) {
                if (job[@"file"] != nil)
                    [NSFileManager.defaultManager removeItemAtPath:job[@"file"] error:nil];
                [download_jobs removeObjectForKey:identifier];
                save_jobs();
            }
        });
        if (list) {
            NSMutableArray *out = [NSMutableArray array];
            for (NSString *key in jobs)
                [out addObject:@{@"id": key, @"url": jobs[key][@"url"] ?: @"", @"state": jobs[key][@"state"] ?: @"",
                        @"bytes": jobs[key][@"bytes"] ?: @0, @"error": jobs[key][@"error"] ?: [NSNull null]}];
            guest_print_json(stdout_fd, @{@"downloads": out});
            return 0;
        }
        if (job == nil) {
            dprintf(stderr_fd, "%s: no download with id %s\n", name, argv[2]);
            return 1;
        }
        if (!collect) {
            guest_print_json(stdout_fd, @{@"forgotten": identifier});
            return 0;
        }
        if (![job[@"state"] isEqual:@"done"]) {
            dprintf(stderr_fd, "%s: download %s is %s\n", name, argv[2], [job[@"state"] UTF8String] ?: "unknown");
            return 1;
        }
        NSString *error = nil;
        if (!guest_copy_into_guest([NSURL fileURLWithPath:job[@"file"]], argv[3], &error)) {
            dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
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
    NSURL *url = count == 1 ? [NSURL URLWithString:guest_string(positional[0])] : nil;
    NSString *scheme = url.scheme.lowercaseString;
    if (url == nil || url.host.length == 0 || !([scheme isEqualToString:@"http"] || [scheme isEqualToString:@"https"])) {
        download_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    NSString *file = output != NULL ? guest_string(output) :
            (url.lastPathComponent.length > 0 && ![url.lastPathComponent isEqualToString:@"/"] ?
                    url.lastPathComponent : @"download");
    // Permission check point: capability "download", target the URL's host,
    // after parsing and before the transfer starts.
    NSString *identifier = [[NSUUID.UUID.UUIDString substringToIndex:8] lowercaseString];
    dispatch_semaphore_t finished = dispatch_semaphore_create(0);
    guest_on_main(5, ^{
        start_downloads();
        download_jobs[identifier] = [@{@"url": url.absoluteString, @"state": @"running"} mutableCopy];
        download_waiters[identifier] = finished;
        save_jobs();
        NSURLSessionDownloadTask *task = [downloads.session downloadTaskWithURL:url];
        task.taskDescription = identifier;
        [task resume];
    });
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
        dprintf(stderr_fd, "%s: %s\n", name, [job[@"error"] UTF8String] ?: "the download failed");
        return 1;
    }
    NSString *error = nil;
    if (!guest_copy_into_guest([NSURL fileURLWithPath:job[@"file"]], file.UTF8String, &error)) {
        dprintf(stderr_fd, "%s: %s (the download is kept as %s)\n", name, error.UTF8String, identifier.UTF8String);
        return 1;
    }
    guest_on_main(5, ^{
        [NSFileManager.defaultManager removeItemAtPath:job[@"file"] error:nil];
        [download_jobs removeObjectForKey:identifier];
        save_jobs();
    });
    guest_print_json(stdout_fd, @{@"id": identifier, @"file": file, @"bytes": job[@"bytes"] ?: @0,
            @"status": job[@"status"] ?: [NSNull null]});
    return 0;
}

#endif
