// termios-install-ipa: hands an app package (.ipa) to an installer app. By
// default through the system open-in menu, which is itself the user's choice.
// With --via livecontainer or sidestore, through the installer's install link
// (scheme://install?url=...): only after a native confirmation that shows the
// package's identity, size and SHA-256 prefix, serving a snapshot of exactly
// those bytes from a one-shot listener on 127.0.0.1.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#import "GuestCommandsSupport.h"
#include <CommonCrypto/CommonDigest.h>

#define INSTALL_LIFETIME 60
#define INSTALL_CONFIRM_TIMEOUT 120
#define INSTALL_CONFIRM_DELAY 0.6
#define INSTALL_OPEN_TIMEOUT 10
#define INSTALL_RETURN_WAIT 120
#define INSTALL_PLIST_LIMIT ((uint32_t) 4 << 20)
#define INSTALL_REQUEST_LIMIT 8192
#define INSTALL_CHUNK 65536

// --- Package inspection ---

static uint16_t read16(const uint8_t *p) { return (uint16_t) (p[0] | p[1] << 8); }
static uint32_t read32(const uint8_t *p) { return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24; }

static bool read_at(int fd, void *buffer, size_t size, off_t offset) {
    return pread(fd, buffer, size, offset) == (ssize_t) size;
}

// Finds Payload/NAME.app/Info.plist in the zip's central directory and returns
// the property list. ZIP64 archives are not supported.
static NSDictionary *package_info(NSString *path, NSString **folder, NSString **error) {
    int fd = open(path.fileSystemRepresentation, O_RDONLY | O_CLOEXEC);
    struct stat info;
    if (fd < 0 || fstat(fd, &info) != 0) {
        *error = @"cannot read the package";
        if (fd >= 0)
            close(fd);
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
                if (parts.count != 3 || ![parts[0] isEqualToString:@"Payload"] || ![parts[1] hasSuffix:@".app"] ||
                        parts[1].length <= 4 || ![parts[2] isEqualToString:@"Info.plist"])
                    continue;
                uint8_t header[30];
                if (compressed > INSTALL_PLIST_LIMIT || uncompressed > INSTALL_PLIST_LIMIT ||
                        !read_at(fd, header, sizeof(header), local) || read32(header) != 0x04034b50) {
                    *error = @"damaged package";
                    break;
                }
                off_t data_offset = (off_t) local + 30 + read16(header + 26) + read16(header + 28);
                NSMutableData *data = [NSMutableData dataWithLength:compressed];
                if (!read_at(fd, data.mutableBytes, compressed, data_offset)) {
                    *error = @"damaged package";
                    break;
                }
                NSData *content = nil;
                if (method == 0) {
                    content = data;
                } else if (method == 8) {
                    if (@available(iOS 13.0, *))
                        content = [data decompressedDataUsingAlgorithm:NSDataCompressionAlgorithmZlib error:nil];
                }
                id parsed = content != nil ? [NSPropertyListSerialization propertyListWithData:content
                        options:NSPropertyListImmutable format:nil error:nil] : nil;
                if (![parsed isKindOfClass:NSDictionary.class] ||
                        ![parsed[@"CFBundleIdentifier"] isKindOfClass:NSString.class]) {
                    *error = @"the package's Info.plist cannot be read";
                    break;
                }
                plist = parsed;
                *folder = parts[1];
                *error = nil;
                break;
            }
            free(directory);
            break;
        }
    }
    free(tail);
    close(fd);
    return plist;
}

// --- HTTP listener ---

@interface TermiosPackageServer : NSObject
@property NSString *file;
@property off_t size;
@property NSString *route;           // "/TOKEN/NAME.ipa"
@property NSString *host;            // "127.0.0.1:PORT", the only Host accepted
@property int listener;
@property int port;
@property dispatch_semaphore_t complete;
@property NSThread *thread;
- (void)stopServing;
- (long long)servedBytes;
- (int)requestCount;
- (double)firstRequest;
- (double)finishedAt;
@end

@implementation TermiosPackageServer {
    atomic_bool stop;
    atomic_llong served;
    atomic_int requests;
    atomic_bool finished;
    double first_request;            // CACurrentMediaTime, set by the server thread
    double finished_at;
}

- (void)stopServing {
    atomic_store(&stop, true);
}

- (long long)servedBytes {
    return atomic_load(&served);
}

- (int)requestCount {
    return atomic_load(&requests);
}

- (double)firstRequest {
    return first_request;
}

- (double)finishedAt {
    return finished_at;
}

- (BOOL)listenOnPort:(int)port error:(NSString **)error {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        *error = @(strerror(errno));
        return NO;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in address = {.sin_len = sizeof(address), .sin_family = AF_INET,
            .sin_port = htons((uint16_t) port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t length = sizeof(address);
    if (bind(fd, (struct sockaddr *) &address, sizeof(address)) != 0 || listen(fd, 4) != 0 ||
            getsockname(fd, (struct sockaddr *) &address, &length) != 0) {
        *error = @(strerror(errno));
        close(fd);
        return NO;
    }
    self.listener = fd;
    self.port = ntohs(address.sin_port);
    self.host = [NSString stringWithFormat:@"127.0.0.1:%d", self.port];
    return YES;
}

static void send_all(int fd, const char *data, size_t length, long long *sent) {
    while (length > 0) {
        ssize_t n = send(fd, data, length, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return;
        data += n;
        length -= (size_t) n;
        if (sent != NULL)
            *sent += n;
    }
}

static void respond(int fd, const char *status) {
    char text[160];
    int length = snprintf(text, sizeof(text), "HTTP/1.1 %s\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", status);
    send_all(fd, text, (size_t) length, NULL);
}

- (void)serveConnection:(int)fd {
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval timeout = {.tv_sec = 30};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    char request[INSTALL_REQUEST_LIMIT + 1];
    size_t used = 0;
    while (used < INSTALL_REQUEST_LIMIT) {
        ssize_t n = recv(fd, request + used, INSTALL_REQUEST_LIMIT - used, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        used += (size_t) n;
        request[used] = '\0';
        if (strstr(request, "\r\n\r\n") != NULL)
            break;
    }
    request[used] = '\0';
    char method[8] = "", target[512] = "";
    if (sscanf(request, "%7s %511s", method, target) != 2) {
        respond(fd, "400 Bad Request");
        return;
    }
    if (strcmp(method, "GET") != 0) {
        respond(fd, "405 Method Not Allowed");
        return;
    }
    // Only an exact Host (no DNS rebinding) and no Origin (no web page).
    NSString *text = [[NSString alloc] initWithBytes:request length:used encoding:NSISOLatin1StringEncoding];
    NSString *host = nil;
    bool origin = false;
    for (NSString *line in [text componentsSeparatedByString:@"\r\n"]) {
        NSRange colon = [line rangeOfString:@":"];
        if (colon.location == NSNotFound)
            continue;
        NSString *field = [line substringToIndex:colon.location].lowercaseString;
        NSString *value = [[line substringFromIndex:colon.location + 1]
                stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
        if ([field isEqualToString:@"host"])
            host = value;
        else if ([field isEqualToString:@"origin"])
            origin = true;
    }
    if (![host isEqualToString:self.host] || origin) {
        respond(fd, "403 Forbidden");
        return;
    }
    if (strcmp(target, self.route.UTF8String) != 0) {
        respond(fd, "404 Not Found");
        return;
    }
    atomic_fetch_add(&requests, 1);
    if (first_request == 0)
        first_request = CACurrentMediaTime();
    char header[256];
    int length = snprintf(header, sizeof(header), "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
            "Content-Length: %lld\r\nConnection: close\r\n\r\n", (long long) self.size);
    send_all(fd, header, (size_t) length, NULL);
    int file = open(self.file.fileSystemRepresentation, O_RDONLY | O_CLOEXEC);
    char *buffer = malloc(INSTALL_CHUNK);
    long long sent = 0;
    off_t offset = 0;
    while (file >= 0 && buffer != NULL && offset < self.size && !atomic_load(&stop)) {
        ssize_t n = pread(file, buffer, INSTALL_CHUNK, offset);
        if (n <= 0)
            break;
        long long before = sent;
        send_all(fd, buffer, (size_t) n, &sent);
        atomic_fetch_add(&served, sent - before);
        if (sent - before != n)
            break;
        offset += n;
    }
    free(buffer);
    if (file >= 0)
        close(file);
    // One successful transfer, then the listener stops.
    if (sent == (long long) self.size && !atomic_exchange(&finished, true)) {
        finished_at = CACurrentMediaTime();
        atomic_store(&stop, true);
        dispatch_semaphore_signal(self.complete);
    }
}

- (void)run {
    double deadline = CACurrentMediaTime() + INSTALL_LIFETIME;
    while (!atomic_load(&stop) && CACurrentMediaTime() < deadline) {
        struct pollfd ready = {.fd = self.listener, .events = POLLIN};
        if (poll(&ready, 1, 200) <= 0)
            continue;
        int connection = accept(self.listener, NULL, NULL);
        if (connection < 0)
            continue;
        // A transfer runs under a background task, so a short switch to the
        // installer does not suspend TermiOS in the middle of it.
        UIBackgroundTaskIdentifier task = [UIApplication.sharedApplication
                beginBackgroundTaskWithName:@"termios-install-ipa" expirationHandler:nil];
        [self serveConnection:connection];
        close(connection);
        if (task != UIBackgroundTaskInvalid)
            [UIApplication.sharedApplication endBackgroundTask:task];
    }
    close(self.listener);
}

@end

// --- Command ---

static void install_usage(int fd, const char *name) {
    dprintf(fd, "usage: %s [--via share|livecontainer|sidestore] [--launch] FILE\n", name);
}

static NSString *sha256_hex(NSString *path) {
    CC_SHA256_CTX context;
    CC_SHA256_Init(&context);
    FILE *file = fopen(path.fileSystemRepresentation, "rb");
    if (file == NULL)
        return nil;
    char buffer[INSTALL_CHUNK];
    size_t n;
    while ((n = fread(buffer, 1, sizeof(buffer), file)) > 0)
        CC_SHA256_Update(&context, buffer, (CC_LONG) n);
    bool failed = ferror(file) != 0;
    fclose(file);
    if (failed)
        return nil;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(digest, &context);
    NSMutableString *hex = [NSMutableString string];
    for (size_t i = 0; i < sizeof(digest); i++)
        [hex appendFormat:@"%02x", digest[i]];
    return hex;
}

// A native confirmation, distinct from guest dialogs (whose title is always
// "A Linux program asks"). Cancel is the preferred action, and Install only
// becomes enabled after a short delay, so a tap or Return meant for something
// else does not confirm.
static int confirm_install(NSString *installer, NSDictionary *details, int stderr_fd, const char *name) {
    return guest_run_ui(INSTALL_CONFIRM_TIMEOUT, stderr_fd, name,
            ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
        NSString *message = [NSString stringWithFormat:@"%@\n%@\nVersion %@\n%@ bytes\nSHA-256 %@…\n\n"
                "The package comes from a program in the Linux guest. Install it only if you started this.",
                [details[@"name"] isKindOfClass:NSString.class] ? details[@"name"] : @"(no name)",
                details[@"bundle_id"], [details[@"version"] isKindOfClass:NSString.class] ? details[@"version"] : @"?",
                details[@"size"],
                [details[@"sha256"] substringToIndex:16]];
        UIAlertController *alert = [UIAlertController
                alertControllerWithTitle:[NSString stringWithFormat:@"Install with %@?", installer]
                                 message:message preferredStyle:UIAlertControllerStyleAlert];
        UIAlertAction *cancel = [UIAlertAction actionWithTitle:@"Cancel" style:UIAlertActionStyleCancel
                                                       handler:^(UIAlertAction *action) { finish(1); }];
        UIAlertAction *install = [UIAlertAction actionWithTitle:@"Install" style:UIAlertActionStyleDestructive
                                                        handler:^(UIAlertAction *action) { finish(0); }];
        install.enabled = NO;
        [alert addAction:cancel];
        [alert addAction:install];
        alert.preferredAction = cancel;
        [presenter presentViewController:alert animated:YES completion:^{
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) (INSTALL_CONFIRM_DELAY * NSEC_PER_SEC)),
                    dispatch_get_main_queue(), ^{
                install.enabled = YES;
            });
        }];
        return alert;
    }, NULL);
}

static NSDictionary<NSString *, NSNumber *> *installed_handlers(void) {
    NSMutableDictionary *found = [NSMutableDictionary dictionary];
    guest_on_main(5, ^{
        for (NSString *scheme in @[@"livecontainer", @"livecontainer2", @"livecontainer3", @"sidestore"]) {
            NSURL *url = [NSURL URLWithString:[scheme stringByAppendingString:@"://"]];
            found[scheme] = @([UIApplication.sharedApplication canOpenURL:url]);
        }
    });
    return found;
}

static bool wait_until_active(double seconds) {
    for (double waited = 0; waited < seconds && !guest_cancelled(); waited += 1)
        if (guest_foreground(1))
            return true;
    return false;
}

int guest_install_ipa_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        install_usage(stdout_fd, name);
        dprintf(stdout_fd, "Hands an .ipa to an installer app and prints a JSON summary. By default\n"
                "through the open-in menu; --via livecontainer or sidestore uses the installer's\n"
                "install link after a confirmation, serving the file once from 127.0.0.1.\n");
        return 0;
    }
    const char *file = NULL, *via = "share";
    bool launch = false, options = true;
    for (int i = 1; i < argc; i++) {
        if (options && strcmp(argv[i], "--") == 0) {
            options = false;
        } else if (options && strcmp(argv[i], "--launch") == 0) {
            launch = true;
        } else if (options && strcmp(argv[i], "--via") == 0 && i + 1 < argc) {
            via = argv[++i];
        } else if ((!options || argv[i][0] != '-') && file == NULL) {
            file = argv[i];
        } else {
            install_usage(stderr_fd, name);
            return GUEST_EXIT_USAGE;
        }
    }
    if (file == NULL || (strcmp(via, "livecontainer") != 0 && strcmp(via, "sidestore") != 0 &&
            strcmp(via, "share") != 0)) {
        install_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    @autoreleasepool {
        // The copy is the snapshot: it is what the package checks, the
        // confirmation and the listener all see.
        NSString *error = nil;
        NSURL *copy = guest_copy_to_temporary(file, &error);
        if (copy == nil) {
            dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
            return GUEST_EXIT_USAGE;
        }
        NSString *folder = nil;
        NSDictionary *plist = package_info(copy.path, &folder, &error);
        NSString *digest = plist != nil ? sha256_hex(copy.path) : nil;
        if (plist == nil || digest == nil) {
            guest_remove_temporary(copy);
            dprintf(stderr_fd, "%s: %s: %s\n", name, file, error.UTF8String ?: "cannot read the package");
            return GUEST_EXIT_USAGE;
        }
        NSString *bundle = plist[@"CFBundleIdentifier"];
        id display = plist[@"CFBundleDisplayName"] ?: plist[@"CFBundleName"];
        id version = plist[@"CFBundleShortVersionString"] ?: plist[@"CFBundleVersion"];
        long long size = (long long) [[NSFileManager.defaultManager attributesOfItemAtPath:copy.path error:nil] fileSize];
        NSString *method = @(via);
        NSMutableDictionary *summary = [@{
            @"bundle_id": guest_clean_text(bundle, true, 200), @"app_folder": guest_clean_text(folder, true, 200),
            @"name": [display isKindOfClass:NSString.class] ? guest_clean_text(display, true, 100) : [NSNull null],
            @"version": [version isKindOfClass:NSString.class] ? guest_clean_text(version, true, 50) : [NSNull null],
            @"size": @(size), @"sha256": digest, @"via": method, @"installers": installed_handlers(),
        } mutableCopy];
        // Permission check point: capability "install-ipa", target the bundle
        // identifier and route (method), after the package is checked and
        // before anything is shown or served.

        if ([method isEqualToString:@"share"]) {
            guest_remove_temporary(copy);
            char *open_in_argv[] = {"termios-open-in", (char *) file, NULL};
            int status = guest_open_in_main(2, open_in_argv, stdin_fd, -1, stderr_fd);
            summary[@"opened"] = @(status == 0);
            guest_print_json(stdout_fd, summary);
            return status;
        }

        NSString *installer = [method isEqualToString:@"livecontainer"] ? @"LiveContainer" : @"SideStore";
        int confirmed = confirm_install(installer, summary, stderr_fd, name);
        if (confirmed != 0) {
            guest_remove_temporary(copy);
            summary[@"opened"] = @NO;
            summary[@"confirmed"] = @NO;
            guest_print_json(stdout_fd, summary);
            return confirmed == GUEST_EXIT_TIMEOUT ? GUEST_EXIT_TIMEOUT : confirmed == 0 ? 1 : confirmed;
        }
        summary[@"confirmed"] = @YES;

        TermiosPackageServer *server = [TermiosPackageServer new];
        server.file = copy.path;
        server.size = (off_t) size;
        server.complete = dispatch_semaphore_create(0);
        uint8_t random[16];
        arc4random_buf(random, sizeof(random));
        NSMutableString *token = [NSMutableString string];
        for (size_t i = 0; i < sizeof(random); i++)
            [token appendFormat:@"%02x", random[i]];
        NSString *safe = [[bundle componentsSeparatedByCharactersInSet:[[NSCharacterSet
                characterSetWithCharactersInString:@"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-"]
                invertedSet]] componentsJoinedByString:@"_"];
        server.route = [NSString stringWithFormat:@"/%@/%@.ipa", token, safe];
        if (![server listenOnPort:0 error:&error]) {
            guest_remove_temporary(copy);
            dprintf(stderr_fd, "%s: cannot listen on 127.0.0.1: %s\n", name, error.UTF8String);
            return 1;
        }
        NSString *download = [NSString stringWithFormat:@"http://127.0.0.1:%d%@", server.port, server.route];
        NSString *scheme = [method isEqualToString:@"livecontainer"] ? @"livecontainer" : @"sidestore";
        NSURL *install = [NSURL URLWithString:[NSString stringWithFormat:@"%@://install?url=%@", scheme,
                guest_query_value(download)]];
        NSURL *launchURL = [method isEqualToString:@"livecontainer"] ?
                [NSURL URLWithString:[NSString stringWithFormat:@"livecontainer://livecontainer-launch?bundle-name=%@",
                        guest_query_value([bundle stringByAppendingString:@".app"])]] : nil;
        summary[@"launch_url"] = launchURL.absoluteString ?: [NSNull null];

        server.thread = [[NSThread alloc] initWithTarget:server selector:@selector(run) object:nil];
        server.thread.name = @"termios-install-ipa";
        [server.thread start];
        double started = CACurrentMediaTime();
        // Covers the switch to the installer until its download starts.
        __block UIBackgroundTaskIdentifier task = UIBackgroundTaskInvalid;
        guest_on_main(5, ^{
            task = [UIApplication.sharedApplication beginBackgroundTaskWithName:@"termios-install-ipa"
                                                              expirationHandler:^{
                [UIApplication.sharedApplication endBackgroundTask:task];
                task = UIBackgroundTaskInvalid;
            }];
        });
        // No answer to the open request is treated as opened: the installer
        // may be in front already, and the download is what counts.
        int status = guest_foreground(3) ? guest_open_url(install, INSTALL_OPEN_TIMEOUT) : GUEST_EXIT_BACKGROUND;
        bool complete = false;
        if (status == 0 || status == GUEST_EXIT_TIMEOUT)
            complete = guest_wait(server.complete, INSTALL_LIFETIME);
        [server stopServing];
        guest_on_main(5, ^{
            if (task != UIBackgroundTaskInvalid)
                [UIApplication.sharedApplication endBackgroundTask:task];
            task = UIBackgroundTaskInvalid;
        });
        while (server.thread.executing)
            usleep(50000);
        guest_remove_temporary(copy);

        summary[@"opened"] = @(status == 0 || status == GUEST_EXIT_TIMEOUT);
        summary[@"download_complete"] = @(complete);
        summary[@"bytes_served"] = @(server.servedBytes);
        summary[@"requests"] = @(server.requestCount);
        summary[@"first_request_s"] = server.firstRequest > 0 ? @(server.firstRequest - started) : [NSNull null];
        summary[@"download_s"] = complete && server.firstRequest > 0 ?
                @(server.finishedAt - server.firstRequest) : [NSNull null];
        summary[@"launch_opened"] = @NO;
        if (complete && launch && launchURL != nil && wait_until_active(INSTALL_RETURN_WAIT))
            summary[@"launch_opened"] = @(guest_open_url(launchURL, INSTALL_OPEN_TIMEOUT) == 0);
        guest_print_json(stdout_fd, summary);

        if (status == GUEST_EXIT_BACKGROUND) {
            dprintf(stderr_fd, "%s: TermiOS is not in the foreground\n", name);
            return status;
        }
        if (status == 1) {
            dprintf(stderr_fd, "%s: the system did not open the %s install link\n", name, installer.UTF8String);
            return 1;
        }
        if (!complete && !guest_cancelled())
            dprintf(stderr_fd, "%s: the installer did not download the package within %d s\n", name, INSTALL_LIFETIME);
        return complete ? 0 : GUEST_EXIT_TIMEOUT;
    }
}

#endif
