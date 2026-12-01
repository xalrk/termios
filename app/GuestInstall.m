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
#import "GuestPolicy.h"
#include <CommonCrypto/CommonDigest.h>

#define INSTALL_LIFETIME 60
#define INSTALL_CONFIRM_TIMEOUT 120
#define INSTALL_CONFIRM_DELAY 0.6
#define INSTALL_OPEN_TIMEOUT 10
#define INSTALL_RETURN_WAIT 120
#define INSTALL_PLIST_LIMIT ((uint32_t) 4 << 20)
// Compressed Info.plist files are small; a bound on the input bounds what
// inflating can produce (zlib expands at most about 1,032 times).
#define INSTALL_PLIST_COMPRESSED_LIMIT ((uint32_t) 64 << 10)
#define INSTALL_HEADER_DEADLINE 5
#define INSTALL_JOIN_LIMIT 3
#define INSTALL_REQUEST_LIMIT 8192
#define INSTALL_CHUNK 65536

// --- Package inspection ---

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
static NSDictionary *package_info(int fd, NSString **folder, NSString **error) {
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

// --- HTTP listener ---

@interface TermiosPackageServer : NSObject
@property int file;                  // the confirmed copy, already unlinked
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
    atomic_int connection;           // the connection being served, or -1
    atomic_bool stop;
    atomic_llong served;
    atomic_int requests;
    atomic_bool finished;
    double first_request;            // CACurrentMediaTime, set by the server thread
    double finished_at;
}

// Also unblocks a transfer in progress, so the command can return at once.
- (void)stopServing {
    atomic_store(&stop, true);
    int fd = atomic_load(&connection);
    if (fd >= 0)
        shutdown(fd, SHUT_RDWR);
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
    atomic_store(&connection, -1);
    self.port = ntohs(address.sin_port);
    self.host = [NSString stringWithFormat:@"127.0.0.1:%d", self.port];
    return YES;
}

static void send_all(int fd, const char *data, size_t length, long long *sent, atomic_bool *stop) {
    while (length > 0 && (stop == NULL || !atomic_load(stop))) {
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
    send_all(fd, text, (size_t) length, NULL, NULL);
}

- (void)serveConnection:(int)fd {
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    struct timeval timeout = {.tv_sec = 30};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    // The whole request header within a few seconds, checking for stop, so a
    // client sending a byte now and then cannot hold the listener.
    char request[INSTALL_REQUEST_LIMIT + 1];
    size_t used = 0;
    double deadline = CACurrentMediaTime() + INSTALL_HEADER_DEADLINE;
    while (used < INSTALL_REQUEST_LIMIT) {
        if (atomic_load(&stop) || CACurrentMediaTime() > deadline) {
            used = 0;
            break;
        }
        struct pollfd ready = {.fd = fd, .events = POLLIN};
        if (poll(&ready, 1, 200) <= 0)
            continue;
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
    // Only an exact Host (no DNS rebinding), and none of the headers browsers
    // add to page-initiated requests. The random path is what keeps web pages
    // out; these checks are a second line.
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
        else if ([field isEqualToString:@"origin"] || [field isEqualToString:@"referer"] ||
                [field hasPrefix:@"sec-fetch-"])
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
    send_all(fd, header, (size_t) length, NULL, &stop);
    int file = self.file;
    char *buffer = malloc(INSTALL_CHUNK);
    long long sent = 0;
    off_t offset = 0;
    while (file >= 0 && buffer != NULL && offset < self.size && !atomic_load(&stop)) {
        ssize_t n = pread(file, buffer, INSTALL_CHUNK, offset);
        if (n <= 0)
            break;
        long long before = sent;
        send_all(fd, buffer, (size_t) n, &sent, &stop);
        atomic_fetch_add(&served, sent - before);
        if (sent - before != n)
            break;
        offset += n;
    }
    free(buffer);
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
        int client = accept(self.listener, NULL, NULL);
        if (client < 0)
            continue;
        atomic_store(&connection, client);
        // A transfer runs under a background task, so a short switch to the
        // installer does not suspend TermiOS in the middle of it. If the time
        // runs out, the transfer stops instead of the app being ended.
        __block UIBackgroundTaskIdentifier task = UIBackgroundTaskInvalid;
        task = [UIApplication.sharedApplication beginBackgroundTaskWithName:@"termios-install-ipa"
                                                          expirationHandler:^{
            [self stopServing];
            [UIApplication.sharedApplication endBackgroundTask:task];
            task = UIBackgroundTaskInvalid;
        }];
        if (!atomic_load(&stop))
            [self serveConnection:client];
        atomic_store(&connection, -1);
        close(client);
        dispatch_async(dispatch_get_main_queue(), ^{
            if (task != UIBackgroundTaskInvalid)
                [UIApplication.sharedApplication endBackgroundTask:task];
            task = UIBackgroundTaskInvalid;
        });
    }
    close(self.listener);
}

@end

// --- Command ---

static void install_usage(int fd, const char *name) {
    dprintf(fd, "usage: %s [--via share|livecontainer|sidestore] [--launch] FILE\n", name);
}

static NSString *sha256_hex(int fd) {
    CC_SHA256_CTX context;
    CC_SHA256_Init(&context);
    char buffer[INSTALL_CHUNK];
    off_t offset = 0;
    ssize_t n;
    while ((n = pread(fd, buffer, sizeof(buffer), offset)) > 0) {
        CC_SHA256_Update(&context, buffer, (CC_LONG) n);
        offset += n;
    }
    if (n < 0)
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
// Every field is one line (guest_clean_line), so a package cannot push the
// real identity out of view; the bundle identifier, checked to be plain,
// comes first.
static int confirm_install(NSString *installer, NSDictionary *details, bool launch, int stderr_fd, const char *name) {
    return guest_run_ui(INSTALL_CONFIRM_TIMEOUT, stderr_fd, name,
            ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
        NSString *message = [NSString stringWithFormat:@"%@\nName: %@\nVersion %@\n%@ bytes\nSHA-256 %@…\n\n%@"
                "The package comes from a program in the Linux guest. Install it only if you started this.",
                details[@"bundle_id"],
                [details[@"name"] isKindOfClass:NSString.class] ? details[@"name"] : @"(no name)",
                [details[@"version"] isKindOfClass:NSString.class] ? details[@"version"] : @"?",
                details[@"size"],
                [details[@"sha256"] substringToIndex:16],
                launch ? [NSString stringWithFormat:@"After installing, %@ starts the app.\n\n", installer] : @""];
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

// The block builds its own dictionary and hands it over complete, so a late
// run after a timeout never changes what the guest thread is printing.
static NSDictionary<NSString *, NSNumber *> *installed_handlers(void) {
    __block NSDictionary *found = @{};
    guest_on_main(5, ^{
        NSMutableDictionary *result = [NSMutableDictionary dictionary];
        for (NSString *scheme in @[@"livecontainer", @"livecontainer2", @"livecontainer3", @"sidestore"]) {
            NSURL *url = [NSURL URLWithString:[scheme stringByAppendingString:@"://"]];
            result[scheme] = @([UIApplication.sharedApplication canOpenURL:url]);
        }
        found = [result copy];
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
    (void) stdin_fd;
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
        // One descriptor for the checks, the hash and the listener: the
        // bytes served are the bytes confirmed, whatever happens to the path.
        int package = open(copy.path.fileSystemRepresentation, O_RDONLY | O_CLOEXEC);
        NSString *folder = nil;
        NSDictionary *plist = package >= 0 ? package_info(package, &folder, &error) : nil;
        NSString *digest = plist != nil ? sha256_hex(package) : nil;
        if (plist == nil || digest == nil) {
            if (package >= 0)
                close(package);
            guest_remove_temporary(copy);
            dprintf(stderr_fd, "%s: %s: %s\n", name, file, error.UTF8String ?: "cannot read the package");
            return GUEST_EXIT_USAGE;
        }
        NSString *bundle = plist[@"CFBundleIdentifier"];
        NSCharacterSet *plain = [[NSCharacterSet characterSetWithCharactersInString:
                @"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-"] invertedSet];
        if (bundle.length == 0 || bundle.length > 200 || [bundle rangeOfCharacterFromSet:plain].location != NSNotFound) {
            close(package);
            guest_remove_temporary(copy);
            dprintf(stderr_fd, "%s: %s: the bundle identifier is not plain letters, digits, '.' and '-'\n", name, file);
            return GUEST_EXIT_USAGE;
        }
        id display = plist[@"CFBundleDisplayName"] ?: plist[@"CFBundleName"];
        id version = plist[@"CFBundleShortVersionString"] ?: plist[@"CFBundleVersion"];
        struct stat package_stat;
        long long size = fstat(package, &package_stat) == 0 ? (long long) package_stat.st_size : 0;
        NSString *method = @(via);
        NSMutableDictionary *summary = [@{
            @"bundle_id": bundle, @"app_folder": guest_clean_line(folder, 200),
            @"name": [display isKindOfClass:NSString.class] ? guest_clean_line(display, 100) : [NSNull null],
            @"version": [version isKindOfClass:NSString.class] ? guest_clean_line(version, 50) : [NSNull null],
            @"size": @(size), @"sha256": digest, @"via": method, @"installers": installed_handlers(),
        } mutableCopy];
        // One labelled row per field, so a long name cannot imitate the rest.
        NSString *rows = [@[
            [@"Name: " stringByAppendingString:[summary[@"name"] isKindOfClass:NSString.class] ? summary[@"name"] : @"(none)"],
            [@"Version: " stringByAppendingString:[summary[@"version"] isKindOfClass:NSString.class] ? summary[@"version"] : @"(none)"],
            [@"Bundle ID: " stringByAppendingString:bundle],
            [NSString stringWithFormat:@"Size: %lld bytes", size],
            [NSString stringWithFormat:@"SHA-256: %@...", [digest substringToIndex:12]],
            [NSString stringWithFormat:@"Through: %@%@", method, launch ? @", then starts it" : @""],
        ] componentsJoinedByString:@GUEST_POLICY_ROW];
        int denied = guest_policy_check_rows(stderr_fd, name, [method isEqualToString:@"share"] ? GUEST_CAP_OPEN_IN :
                GUEST_CAP_INSTALL, "", rows.UTF8String);
        if (denied) {
            close(package);
            guest_remove_temporary(copy);
            return denied;
        }

        if ([method isEqualToString:@"share"]) {
            close(package);
            int status = guest_open_in_copy(copy, GUEST_UI_DEFAULT_TIMEOUT, stderr_fd, name);
            summary[@"opened"] = @(status == 0);
            guest_print_json(stdout_fd, summary);
            return status;
        }
        // The listener serves from the descriptor; the path is gone.
        guest_remove_temporary(copy);

        NSString *installer = [method isEqualToString:@"livecontainer"] ? @"LiveContainer" : @"SideStore";
        int confirmed = confirm_install(installer, summary, launch, stderr_fd, name);
        if (confirmed != 0) {
            close(package);
            summary[@"opened"] = @NO;
            summary[@"confirmed"] = @NO;
            guest_print_json(stdout_fd, summary);
            return confirmed == GUEST_EXIT_TIMEOUT ? GUEST_EXIT_TIMEOUT : confirmed == 0 ? 1 : confirmed;
        }
        summary[@"confirmed"] = @YES;

        TermiosPackageServer *server = [TermiosPackageServer new];
        server.file = package;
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
            close(package);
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
        // stopServing shut the connection down, so the thread ends promptly;
        // the wait is bounded all the same.
        for (int waited = 0; server.thread.executing && waited < INSTALL_JOIN_LIMIT * 20; waited++)
            usleep(50000);
        if (!server.thread.executing)
            close(package);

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
