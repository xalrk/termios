// A custom scheme gives the page a real origin (app://localhost), so ES
// modules, fetch() of bundled files, localStorage and history.pushState
// work as they do on a web server; file:// URLs block modules and fetch.
// A path without a file extension that matches no file is answered with
// index.html, so client-side routes survive a reload.
#import "TWASchemeHandler.h"

@implementation TWASchemeHandler {
    NSString *_root;
    NSString *_policy;
    NSDictionary *_types;
}

- (instancetype)initWithRoot:(NSString *)root allowedHosts:(NSArray *)hosts {
    self = [super init];
    if (self) {
        _root = [root stringByStandardizingPath];
        // No remote code: scripts only from the bundle; network access only
        // to the hosts allowed at build time.
        NSString *remote = @"";
        for (NSString *host in hosts)
            remote = [remote stringByAppendingString:[NSString stringWithFormat:@" https://%@", host]];
        _policy = [NSString stringWithFormat:
                                @"default-src 'self' data: blob:; script-src 'self' 'unsafe-inline' "
                                @"'wasm-unsafe-eval'; style-src 'self' 'unsafe-inline'; img-src 'self' data: "
                                @"blob:%@; media-src 'self' data: blob:%@; font-src 'self' data:; "
                                @"connect-src 'self'%@",
                                remote, remote, remote];
        _types = @{
            @"html" : @"text/html; charset=utf-8",
            @"htm" : @"text/html; charset=utf-8",
            @"js" : @"text/javascript; charset=utf-8",
            @"mjs" : @"text/javascript; charset=utf-8",
            @"css" : @"text/css; charset=utf-8",
            @"json" : @"application/json",
            @"map" : @"application/json",
            @"webmanifest" : @"application/manifest+json",
            @"txt" : @"text/plain; charset=utf-8",
            @"svg" : @"image/svg+xml",
            @"png" : @"image/png",
            @"jpg" : @"image/jpeg",
            @"jpeg" : @"image/jpeg",
            @"gif" : @"image/gif",
            @"webp" : @"image/webp",
            @"ico" : @"image/x-icon",
            @"woff" : @"font/woff",
            @"woff2" : @"font/woff2",
            @"ttf" : @"font/ttf",
            @"wasm" : @"application/wasm",
            @"mp3" : @"audio/mpeg",
            @"mp4" : @"video/mp4",
        };
    }
    return self;
}

- (NSString *)fileForPath:(NSString *)path {
    NSFileManager *files = [NSFileManager defaultManager];
    NSString *file = [[_root stringByAppendingPathComponent:path] stringByStandardizingPath];
    if (![file hasPrefix:_root])
        return nil;  // ".." outside the web root
    BOOL directory = NO;
    if ([files fileExistsAtPath:file isDirectory:&directory]) {
        if (!directory)
            return file;
        NSString *index = [file stringByAppendingPathComponent:@"index.html"];
        if ([files fileExistsAtPath:index])
            return index;
    }
    if ([[path pathExtension] length] == 0)
        return [_root stringByAppendingPathComponent:@"index.html"];
    return nil;
}

- (void)webView:(WKWebView *)webView startURLSchemeTask:(id<WKURLSchemeTask>)task {
    NSURL *url = [[task request] URL];
    NSString *path = [url path];
    if ([path length] == 0)
        path = @"/";
    NSString *file = [self fileForPath:path];
    NSData *data = file ? [NSData dataWithContentsOfFile:file] : nil;
    NSInteger status = data ? 200 : 404;
    if (!data)
        data = [@"Not found" dataUsingEncoding:NSUTF8StringEncoding];
    NSString *type = data && file ? _types[[[file pathExtension] lowercaseString]] : nil;
    if (!type)
        type = status == 200 ? @"application/octet-stream" : @"text/plain; charset=utf-8";
    NSDictionary *headers = @{
        @"Content-Type" : type,
        @"Content-Length" : [NSString stringWithFormat:@"%lu", (unsigned long)[data length]],
        @"Content-Security-Policy" : _policy,
        @"Cache-Control" : @"no-cache",
    };
    NSHTTPURLResponse *response = [[NSHTTPURLResponse alloc] initWithURL:url
                                                              statusCode:status
                                                             HTTPVersion:@"HTTP/1.1"
                                                            headerFields:headers];
    [task didReceiveResponse:response];
    [task didReceiveData:data];
    [task didFinish];
}

- (void)webView:(WKWebView *)webView stopURLSchemeTask:(id<WKURLSchemeTask>)task {
    // Responses are sent synchronously; nothing to cancel.
}

@end
