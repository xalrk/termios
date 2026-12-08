// termios serve: a small static file server for a guest directory, so a page
// can be previewed or tested without installing a web server package. It runs
// as the calling guest process, reading files through the guest VFS, and
// serves until it is interrupted (for example with `kill` or Ctrl-C).

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#import "GuestCommandsSupport.h"
#import "GuestPolicy.h"

#define SERVE_REQUEST_LIMIT 8192
#define SERVE_FILE_LIMIT ((size_t) 256 << 20)

static NSString *content_type(NSString *path) {
    static NSDictionary<NSString *, NSString *> *types;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        types = @{@"html": @"text/html; charset=utf-8", @"htm": @"text/html; charset=utf-8",
                @"css": @"text/css; charset=utf-8", @"js": @"text/javascript; charset=utf-8",
                @"mjs": @"text/javascript; charset=utf-8", @"json": @"application/json",
                @"txt": @"text/plain; charset=utf-8", @"svg": @"image/svg+xml", @"png": @"image/png",
                @"jpg": @"image/jpeg", @"jpeg": @"image/jpeg", @"gif": @"image/gif", @"webp": @"image/webp",
                @"ico": @"image/x-icon", @"wasm": @"application/wasm", @"pdf": @"application/pdf",
                @"woff": @"font/woff", @"woff2": @"font/woff2", @"mp4": @"video/mp4"};
    });
    return types[path.pathExtension.lowercaseString] ?: @"application/octet-stream";
}

static void send_all(int fd, const void *data, size_t length) {
    const char *bytes = data;
    while (length > 0) {
        ssize_t n = send(fd, bytes, length, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return;
        bytes += n;
        length -= (size_t) n;
    }
}

static void respond(int fd, int status, const char *reason, NSString *type, NSData *body, bool head) {
    NSString *header = [NSString stringWithFormat:@"HTTP/1.1 %d %s\r\nContent-Type: %@\r\nContent-Length: %lu\r\n"
            "Cache-Control: no-store\r\nConnection: close\r\n\r\n", status, reason, type, (unsigned long) body.length];
    NSData *bytes = [header dataUsingEncoding:NSUTF8StringEncoding];
    send_all(fd, bytes.bytes, bytes.length);
    if (!head)
        send_all(fd, body.bytes, body.length);
}

// Maps a request target to a guest path under root, refusing ".." segments.
static NSString *resolve_target(NSString *root, NSString *target) {
    NSString *path = [[target componentsSeparatedByString:@"?"].firstObject stringByRemovingPercentEncoding];
    if (path == nil || ![path hasPrefix:@"/"])
        return nil;
    for (NSString *part in [path componentsSeparatedByString:@"/"]) {
        if ([part isEqualToString:@".."])
            return nil;
    }
    NSString *joined = [root stringByAppendingString:path];
    if ([path hasSuffix:@"/"] || guest_is_directory(joined.UTF8String))
        joined = [joined stringByAppendingPathComponent:@"index.html"];
    return joined;
}

int guest_serve_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        guest_printf(stdout_fd, "usage: %s [-p PORT] [-a] [DIRECTORY]\nServes DIRECTORY (default .) over HTTP on "
                "127.0.0.1 (all interfaces with -a, which needs the net.listen permission) until interrupted.\n",
                name);
        return 0;
    }
    __block long port = 8000;
    __block bool all = false;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "p:a", ^bool(char option, const char *value) {
        if (option == 'a') {
            all = true;
            return true;
        }
        char *end = NULL;
        port = strtol(value, &end, 10);
        return end != value && *end == '\0' && port >= 1 && port <= 65535;
    }, positional);
    if (count < 0 || count > 1) {
        guest_printf(stderr_fd, "usage: %s [-p PORT] [-a] [DIRECTORY]\n", name);
        return GUEST_EXIT_USAGE;
    }
    const char *directory = count == 1 ? positional[0] : ".";
    if (!guest_is_directory(directory)) {
        guest_printf(stderr_fd, "%s: %s: not a directory\n", name, directory);
        return GUEST_EXIT_USAGE;
    }
    // Listening on every interface makes the files reachable from other
    // devices. This socket is the app's own, so the kernel's net.listen rule
    // does not see it: the command checks the permission itself.
    if (all && !guest_policy_allowed_always(GUEST_CAP_NET_LISTEN, "")) {
        guest_printf(stderr_fd, "%s: -a needs Allow servers on the local network (net.listen), which is off; turn it on "
                "in Settings, Permissions (termios permissions open), or serve on 127.0.0.1 without -a\n", name);
        return GUEST_EXIT_DENIED;
    }
    NSString *root = guest_string(directory);
    if ([root hasSuffix:@"/"] && root.length > 1)
        root = [root substringToIndex:root.length - 1];
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in address = {.sin_len = sizeof(address), .sin_family = AF_INET, .sin_port = htons((uint16_t) port),
            .sin_addr.s_addr = htonl(all ? INADDR_ANY : INADDR_LOOPBACK)};
    if (listener < 0 || bind(listener, (struct sockaddr *) &address, sizeof(address)) != 0 || listen(listener, 16) != 0) {
        guest_printf(stderr_fd, "%s: cannot listen on port %ld: %s\n", name, port, strerror(errno));
        if (listener >= 0)
            close(listener);
        return 1;
    }
    guest_print_json(stdout_fd, @{@"serving": root, @"url": [NSString stringWithFormat:@"http://127.0.0.1:%ld/", port],
            @"all_interfaces": @(all)});
    int status = 0;
    while (!guest_cancelled()) {
        // Turning net.listen off (in Settings, by safe mode or with termios
        // permissions) ends a server on every interface at once; its socket
        // is the app's, so the kernel's switch does not reach it.
        if (all && !guest_policy_allowed_always(GUEST_CAP_NET_LISTEN, "")) {
            guest_printf(stderr_fd, "%s: stopped: Allow servers on the local network (net.listen) was turned off\n",
                    name);
            status = GUEST_EXIT_DENIED;
            break;
        }
        struct pollfd ready = {.fd = listener, .events = POLLIN};
        if (poll(&ready, 1, 200) <= 0)
            continue;
        int client = accept(listener, NULL, NULL);
        if (client < 0)
            continue;
        setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        struct timeval timeout = {.tv_sec = 10};
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        char request[SERVE_REQUEST_LIMIT + 1];
        size_t used = 0;
        while (used < SERVE_REQUEST_LIMIT) {
            ssize_t n = recv(client, request + used, SERVE_REQUEST_LIMIT - used, 0);
            if (n <= 0)
                break;
            used += (size_t) n;
            request[used] = '\0';
            if (strstr(request, "\r\n\r\n") != NULL)
                break;
        }
        request[used] = '\0';
        @autoreleasepool {
            char method[8] = "", target[2048] = "";
            NSData *empty = [NSData data];
            if (sscanf(request, "%7s %2047s", method, target) != 2) {
                respond(client, 400, "Bad Request", @"text/plain", empty, false);
            } else if (strcmp(method, "GET") != 0 && strcmp(method, "HEAD") != 0) {
                respond(client, 405, "Method Not Allowed", @"text/plain", empty, false);
            } else {
                NSString *path = resolve_target(root, guest_string(target));
                NSString *error = nil;
                NSData *body = path != nil ? guest_read_file(path.UTF8String, SERVE_FILE_LIMIT, &error) : nil;
                if (body == nil)
                    respond(client, path == nil ? 400 : 404, path == nil ? "Bad Request" : "Not Found", @"text/plain",
                            [@"not found\n" dataUsingEncoding:NSUTF8StringEncoding], strcmp(method, "HEAD") == 0);
                else
                    respond(client, 200, "OK", content_type(path), body, strcmp(method, "HEAD") == 0);
            }
        }
        close(client);
    }
    close(listener);
    return status;
}

#endif
