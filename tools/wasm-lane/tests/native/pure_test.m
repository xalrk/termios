// Tests for app/GuestJitPure.m on a Mac:
//
//   clang -fobjc-arc -Wall -Wextra -Werror -DGUEST_ARM64=1 -Iapp -framework Foundation \
//       app/GuestJitCore.c app/GuestJitPure.m tools/wasm-lane/tests/native/pure_test.m -o pure_test

#import <Foundation/Foundation.h>
#import "GuestJitPure.h"

static int failures;
#define CHECK(condition) do { if (!(condition)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); failures++; } } while (0)

static NSString *hash_of(NSString *text) {
    return jit_sha256_hex([text dataUsingEncoding:NSUTF8StringEncoding]);
}

static NSDictionary *check(id body, NSString *job) {
    NSString *error = nil;
    NSDictionary *out = jit_check_page_message(body, job, &error);
    CHECK((out == nil) == (error != nil));
    return out;
}

int main(void) {
    @autoreleasepool {
        // Container round trip, with tampering and bounds.
        NSData *a = [@"alpha" dataUsingEncoding:NSUTF8StringEncoding];
        NSData *b = [NSData data];
        NSDictionary *blobs = @{jit_sha256_hex(a): a, jit_sha256_hex(b): b};
        NSData *pack = jit_pack_encode(@{@"kind": @"response", @"n": @1}, blobs);
        NSDictionary<NSString *, NSData *> *back = nil;
        NSString *error = nil;
        NSDictionary *header = jit_pack_decode(pack, YES, &back, &error);
        CHECK(header != nil && [header[@"n"] isEqual:@1] && [back isEqualToDictionary:blobs]);
        NSMutableData *tampered = [pack mutableCopy];
        ((char *) tampered.mutableBytes)[tampered.length - 1] ^= 1;
        CHECK(jit_pack_decode(tampered, YES, &back, &error) == nil && [error containsString:@"hash"]);
        CHECK(jit_pack_decode([pack subdataWithRange:NSMakeRange(0, pack.length - 1)], NO, &back, &error) == nil);
        CHECK(jit_pack_decode([@"TLP1" dataUsingEncoding:NSUTF8StringEncoding], NO, &back, &error) == nil);
        CHECK([jit_sha256_hex([@"abc" dataUsingEncoding:NSUTF8StringEncoding])
                isEqualToString:@"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"]);

        // Requests.
        NSDictionary *request = @{@"protocol": @1, @"kind": @"request", @"tool": @"tsc", @"args": @[@"--noEmit"],
                @"cwd": @"/root/p", @"env": @{}, @"options": @{@"tool_dir": @"/usr/local/lib/termios-jit/vendor/typescript"},
                @"files": @[@{@"p": @"/root/p/a.ts", @"s": @3, @"h": hash_of(@"abc")}], @"roots": @[@"/root/p"]};
        CHECK(jit_check_request(request) == nil);
        NSMutableDictionary *bad = [request mutableCopy];
        bad[@"tool"] = @"node";
        CHECK(jit_check_request(bad) != nil);
        bad = [request mutableCopy];
        bad[@"cwd"] = @"/root/../p";
        CHECK(jit_check_request(bad) != nil);
        bad = [request mutableCopy];
        bad[@"files"] = @[@{@"p": @"relative"}];
        CHECK(jit_check_request(bad) != nil);
        bad = [request mutableCopy];
        bad[@"args"] = @[@1];
        CHECK(jit_check_request(bad) != nil);
        bad = [request mutableCopy];
        bad[@"collect"] = @{@"policy": @"tsc", @"roots": @[@"/root/p"], @"tool_dir": @"/elsewhere", @"tool_files": @[]};
        CHECK(jit_check_request(bad) != nil);
        bad[@"collect"] = @{@"policy": @"tsc", @"roots": @[@"/root/p"],
                @"tool_dir": @"/usr/local/lib/termios-jit/vendor/typescript", @"tool_files": @[@"package.json"]};
        CHECK(jit_check_request(bad) == nil);

        // Page messages.
        CHECK(check(@{@"t": @"ready", @"protocol": @1, @"engine": @"x"}, nil) != nil);
        CHECK(check(@{@"t": @"ready", @"protocol": @2}, nil) == nil);
        CHECK(check(@"text", @"j1") == nil);
        CHECK(check(@{@"t": @"eval", @"id": @"j1"}, @"j1") == nil);
        CHECK(check(@{@"t": @"need", @"id": @"j1", @"h": @[hash_of(@"x")]}, @"j1") != nil);
        CHECK(check(@{@"t": @"need", @"id": @"j2", @"h": @[]}, @"j1") == nil);
        CHECK(check(@{@"t": @"need", @"id": @"j1", @"h": @[@"zz"]}, @"j1") == nil);
        CHECK(check(@{@"t": @"need", @"id": @"j1/x", @"h": @[]}, @"j1/x") == nil);
        CHECK(check(@{@"t": @"progress", @"id": @"j1", @"phase": @"read", @"n": @250}, @"j1") != nil);
        CHECK(check(@{@"t": @"error", @"code": @"vendor-missing", @"message": @"m"}, nil) != nil);
        NSString *b64 = [a base64EncodedStringWithOptions:0];
        NSDictionary *outMessage = check(@{@"t": @"out", @"id": @"j1", @"files":
                @[@{@"p": @"/root/p/dist/a.js", @"h": jit_sha256_hex(a), @"n": @5, @"b64": b64}]}, @"j1");
        CHECK([outMessage[@"files"][0][@"data"] isEqualToData:a]);
        CHECK(check(@{@"t": @"out", @"id": @"j1", @"files":
                @[@{@"p": @"/root/p/../etc/x", @"h": jit_sha256_hex(a), @"n": @5, @"b64": b64}]}, @"j1") == nil);
        CHECK(check(@{@"t": @"out", @"id": @"j1", @"files":
                @[@{@"p": @"/root/p/a.js", @"h": hash_of(@"other"), @"n": @5, @"b64": b64}]}, @"j1") == nil);
        NSDictionary *result = @{@"t": @"result", @"id": @"j1", @"status": @"ok", @"exit_code": @2, @"stdout": @"x",
                @"stderr": @"", @"diagnostics": @[@{@"code": @2322, @"line": @1, @"column": @2, @"category": @"error",
                @"message": @"m", @"file": @"a.ts", @"start": @0, @"length": @1, @"extra": @"dropped"}],
                @"outputs": @[], @"misses": @[@"/root/p/x.js"], @"outside": @[], @"timing": @{@"run_ms": @12.5, @"bad": @"x"},
                @"tool_version": @"6.0.3", @"injected": @"dropped"};
        NSDictionary *clean = check(result, @"j1");
        CHECK(clean != nil && clean[@"injected"] == nil && clean[@"diagnostics"][0][@"extra"] == nil &&
                clean[@"timing"][@"bad"] == nil && [clean[@"exit_code"] isEqual:@2]);
        NSMutableDictionary *r = [result mutableCopy];
        r[@"exit_code"] = @300;
        CHECK(check(r, @"j1") == nil);
        r = [result mutableCopy];
        r[@"exit_code"] = @(NAN);
        CHECK(check(r, @"j1") == nil);
        r = [result mutableCopy];
        r[@"status"] = @"done";
        CHECK(check(r, @"j1") == nil);
        r = [result mutableCopy];
        r[@"misses"] = @[@"relative"];
        CHECK(check(r, @"j1") == nil);
        r = [result mutableCopy];
        r[@"stdout"] = [@"" stringByPaddingToLength:(16 << 20) + 1 withString:@"x" startingAtIndex:0];
        CHECK(check(r, @"j1") == nil);
        r = [result mutableCopy];
        r[@"status"] = @"timeout";
        r[@"exit_code"] = NSNull.null;
        CHECK(check(r, @"j1") != nil);

        // Between jobs nothing addressed to a job is accepted, and a message
        // keeps only the fields the protocol defines.
        CHECK(check(result, nil) == nil);
        CHECK(check(@{@"t": @"need", @"id": @"j1", @"h": @[]}, nil) == nil);
        NSDictionary *ready = check(@{@"t": @"ready", @"protocol": @1, @"engine": @"e", @"tools": @[@"tsc"],
                @"run": @"x"}, nil);
        CHECK(ready != nil && ready[@"run"] == nil && ready[@"tools"] == nil);
        CHECK(check(@{@"t": @"ready", @"protocol": @1, @"engine": @5}, nil) == nil);
        // Output entries: no file over 64 MiB, no path outside the rules, in
        // both the out message and the result's list.
        CHECK(check(@{@"t": @"out", @"id": @"j1", @"files":
                @[@{@"p": @"/root/p/a.js", @"h": jit_sha256_hex(a), @"n": @((64 << 20) + 1), @"b64": b64}]}, @"j1") == nil);
        CHECK(check(@{@"t": @"out", @"id": @"j1", @"files":
                @[@{@"p": @"dist/a.js", @"h": jit_sha256_hex(a), @"n": @5, @"b64": b64}]}, @"j1") == nil);
        r = [result mutableCopy];
        r[@"outputs"] = @[@{@"p": @"/root/p/./a.js", @"h": jit_sha256_hex(a), @"n": @5}];
        CHECK(check(r, @"j1") == nil);
        r = [result mutableCopy];
        r[@"outputs"] = @[@{@"p": @"/root/p/a.js", @"h": @"not-a-hash", @"n": @5}];
        CHECK(check(r, @"j1") == nil);
        r = [result mutableCopy];
        r[@"outside"] = @[@"/root/p/x", @7];
        CHECK(check(r, @"j1") == nil);
        // A request whose blob does not match its hash is still decoded when
        // verification is left for later (the command checks every blob after
        // the permission check, before anything runs).
        NSData *wrong = jit_pack_encode(@{@"kind": @"request"}, @{hash_of(@"other"): a});
        CHECK(jit_pack_decode(wrong, YES, &back, &error) == nil);
        CHECK(jit_pack_decode(wrong, NO, &back, &error) != nil &&
                ![jit_sha256_hex(back[hash_of(@"other")]) isEqualToString:hash_of(@"other")]);
    }
    printf("%s\n", failures ? "pure checks FAILED" : "pure checks passed");
    return failures ? 1 : 0;
}
