// Foundation-only helpers for termios jit-exec; see GuestJitPure.h.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <CommonCrypto/CommonDigest.h>
#import <Foundation/Foundation.h>
#include <math.h>
#import "GuestJitPure.h"

NSString *jit_sha256_hex(NSData *data) {
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data.bytes, (CC_LONG) data.length, digest);
    char hex[2 * CC_SHA256_DIGEST_LENGTH + 1];
    for (int i = 0; i < CC_SHA256_DIGEST_LENGTH; i++)
        snprintf(hex + 2 * i, 3, "%02x", digest[i]);
    return @(hex);
}

static BOOL is_hash(id value) {
    if (![value isKindOfClass:NSString.class] || [value length] != 64)
        return NO;
    for (NSUInteger i = 0; i < 64; i++) {
        unichar c = [value characterAtIndex:i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
            return NO;
    }
    return YES;
}

static BOOL is_number(id value) {
    if (![value isKindOfClass:NSNumber.class])
        return NO;
    double d = [value doubleValue];
    return d == d && d != INFINITY && d != -INFINITY;
}

static BOOL is_path(id value) {
    return [value isKindOfClass:NSString.class] && jit_valid_path([value UTF8String]);
}

NSDictionary *jit_pack_decode(NSData *data, BOOL verify, NSDictionary<NSString *, NSData *> **blobs, NSString **error) {
    size_t header_offset, header_length, region_offset;
    if (!jit_pack_parse(data.bytes, data.length, &header_offset, &header_length, &region_offset)) {
        *error = @"not a TLP1 container";
        return nil;
    }
    NSData *json = [data subdataWithRange:NSMakeRange(header_offset, header_length)];
    id header = [NSJSONSerialization JSONObjectWithData:json options:0 error:nil];
    if (![header isKindOfClass:NSDictionary.class]) {
        *error = @"the header is not a JSON object";
        return nil;
    }
    NSMutableDictionary *out = [NSMutableDictionary dictionary];
    id list = header[@"blobs"] ?: @[];
    if (![list isKindOfClass:NSArray.class]) {
        *error = @"blobs is not an array";
        return nil;
    }
    size_t region_length = data.length - region_offset;
    for (id blob in list) {
        if (![blob isKindOfClass:NSDictionary.class] || !is_hash(blob[@"h"]) || !is_number(blob[@"o"]) ||
                !is_number(blob[@"n"]) || [blob[@"o"] doubleValue] < 0 || [blob[@"n"] doubleValue] < 0 ||
                !jit_pack_blob_ok([blob[@"o"] unsignedLongLongValue], [blob[@"n"] unsignedLongLongValue], region_length)) {
            *error = @"a blob lies outside the container";
            return nil;
        }
        NSData *bytes = [data subdataWithRange:NSMakeRange(region_offset + [blob[@"o"] unsignedLongLongValue],
                [blob[@"n"] unsignedLongLongValue])];
        if (verify && ![jit_sha256_hex(bytes) isEqualToString:blob[@"h"]]) {
            *error = [NSString stringWithFormat:@"blob %@ does not match its hash", blob[@"h"]];
            return nil;
        }
        out[blob[@"h"]] = bytes;
    }
    *blobs = out;
    return header;
}

NSData *jit_pack_encode(NSDictionary *header, NSDictionary<NSString *, NSData *> *blobs) {
    NSMutableArray *list = [NSMutableArray array];
    unsigned long long offset = 0;
    NSArray *keys = blobs.allKeys;
    for (NSString *h in keys) {
        [list addObject:@{@"h": h, @"o": @(offset), @"n": @(blobs[h].length)}];
        offset += blobs[h].length;
    }
    NSMutableDictionary *full = [header mutableCopy];
    full[@"blobs"] = list;
    NSData *json = [NSJSONSerialization dataWithJSONObject:full options:0 error:nil];
    if (json == nil)
        return nil;
    NSMutableData *out = [NSMutableData dataWithLength:8];
    jit_pack_prefix(out.mutableBytes, (uint32_t) json.length);
    [out appendData:json];
    for (NSString *h in keys)
        [out appendData:blobs[h]];
    return out;
}

static BOOL string_array(id value, NSUInteger max_count, NSUInteger max_length) {
    if (![value isKindOfClass:NSArray.class] || [value count] > max_count)
        return NO;
    for (id item in value)
        if (![item isKindOfClass:NSString.class] || [item length] > max_length)
            return NO;
    return YES;
}

NSString *jit_check_request(NSDictionary *header) {
    if (![header[@"protocol"] isEqual:@1] || ![header[@"kind"] isEqual:@"request"])
        return @"not a version 1 request";
    enum jit_policy policy;
    if (![header[@"tool"] isKindOfClass:NSString.class] || !jit_policy_named([header[@"tool"] UTF8String], &policy))
        return @"unknown tool";
    if (!string_array(header[@"args"], 4096, 65536))
        return @"args must be a list of strings";
    if (!is_path(header[@"cwd"]))
        return @"cwd must be an absolute, normalized path";
    id env = header[@"env"] ?: @{};
    if (![env isKindOfClass:NSDictionary.class] || [env count] > 64)
        return @"env must be an object";
    for (id key in env)
        if (![key isKindOfClass:NSString.class] || ![env[key] isKindOfClass:NSString.class] || [env[key] length] > 4096)
            return @"env values must be strings";
    id options = header[@"options"];
    if (![options isKindOfClass:NSDictionary.class] || !is_path(options[@"tool_dir"]))
        return @"options.tool_dir must be an absolute, normalized path";
    if (options[@"lib_dir"] != nil && !is_path(options[@"lib_dir"]))
        return @"options.lib_dir must be an absolute, normalized path";
    if (options[@"timeout_ms"] != nil && !is_number(options[@"timeout_ms"]))
        return @"options.timeout_ms must be a number";
    if (options[@"require_version"] != nil && ![options[@"require_version"] isKindOfClass:NSString.class])
        return @"options.require_version must be a string";
    id collect = header[@"collect"];
    if (collect != nil) {
        if (![collect isKindOfClass:NSDictionary.class] || ![collect[@"policy"] isEqual:header[@"tool"]])
            return @"collect.policy must name the tool";
        if (!string_array(collect[@"roots"], 16, 4096) || [collect[@"roots"] count] == 0)
            return @"collect.roots must list directories";
        for (id root in collect[@"roots"])
            if (!is_path(root))
                return @"collect.roots must be absolute, normalized paths";
        if (![collect[@"tool_dir"] isEqual:options[@"tool_dir"]])
            return @"collect.tool_dir must equal options.tool_dir";
        if (!string_array(collect[@"tool_files"], 64, 256))
            return @"collect.tool_files must list patterns";
        return nil;
    }
    id files = header[@"files"];
    if (![files isKindOfClass:NSArray.class] || [files count] > JIT_MAX_ENTRIES)
        return @"files must be a list";
    for (id f in files) {
        if (![f isKindOfClass:NSDictionary.class] || !is_path(f[@"p"]))
            return @"every file needs an absolute, normalized path";
        if (f[@"h"] != nil && !is_hash(f[@"h"]))
            return @"a file hash is not SHA-256 hex";
        if (f[@"s"] != nil && !is_number(f[@"s"]))
            return @"a file size is not a number";
        if (f[@"l"] != nil && (![f[@"l"] isKindOfClass:NSString.class] || [f[@"l"] length] > 4096))
            return @"a link target is not a string";
    }
    if (!string_array(header[@"roots"] ?: @[], 64, 4096))
        return @"roots must be a list of paths";
    return nil;
}

// --- Page messages ---

// Characters counted so far in the message being checked. Messages are
// checked one at a time on the main thread.
static NSUInteger total;

static BOOL budget(NSString *text) {
    total += text.length;
    return total <= JIT_MESSAGE_LIMIT;
}

static NSString *string_field(NSDictionary *m, NSString *key, NSUInteger limit, BOOL optional, NSMutableDictionary *out) {
    id value = m[key];
    if (value == nil || value == NSNull.null) {
        if (!optional)
            return [NSString stringWithFormat:@"%@ is missing", key];
        out[key] = NSNull.null;
        return nil;
    }
    if (![value isKindOfClass:NSString.class] || [value length] > limit || !budget(value))
        return [NSString stringWithFormat:@"%@ must be a string of at most %lu characters", key, (unsigned long) limit];
    out[key] = value;
    return nil;
}

static NSString *path_list(NSDictionary *m, NSString *key, NSUInteger limit, NSMutableDictionary *out) {
    id value = m[key] ?: @[];
    if (![value isKindOfClass:NSArray.class] || [value count] > limit)
        return [NSString stringWithFormat:@"%@ must be a list of at most %lu paths", key, (unsigned long) limit];
    for (id p in value)
        if (!is_path(p) || !budget(p))
            return [NSString stringWithFormat:@"%@ holds an invalid path", key];
    out[key] = value;
    return nil;
}

static NSString *number_dictionary(NSDictionary *m, NSString *key, NSMutableDictionary *out) {
    id value = m[key];
    if (value == nil || value == NSNull.null)
        return nil;
    if (![value isKindOfClass:NSDictionary.class] || [value count] > 64)
        return [NSString stringWithFormat:@"%@ must be an object of numbers", key];
    NSMutableDictionary *clean = [NSMutableDictionary dictionary];
    for (id k in value) {
        if (![k isKindOfClass:NSString.class] || [k length] > 64)
            return [NSString stringWithFormat:@"%@ has an invalid key", key];
        if (is_number(value[k]))
            clean[k] = value[k];
    }
    out[key] = clean;
    return nil;
}

static NSString *check_diagnostics(id value, NSMutableDictionary *out) {
    if (value == nil || value == NSNull.null) {
        out[@"diagnostics"] = NSNull.null;
        return nil;
    }
    if (![value isKindOfClass:NSArray.class] || [value count] > 100000)
        return @"diagnostics must be a list";
    NSMutableArray *clean = [NSMutableArray arrayWithCapacity:[value count]];
    for (id d in value) {
        if (![d isKindOfClass:NSDictionary.class])
            return @"a diagnostic is not an object";
        NSMutableDictionary *entry = [NSMutableDictionary dictionary];
        for (NSString *key in @[@"code", @"line", @"column", @"start", @"length"]) {
            id v = d[key];
            entry[key] = is_number(v) ? v : NSNull.null;
        }
        for (NSString *key in @[@"category", @"message", @"file"]) {
            id v = d[key];
            if ([v isKindOfClass:NSString.class] && [v length] <= 65536 && budget(v))
                entry[key] = v;
            else if (v == nil || v == NSNull.null)
                entry[key] = NSNull.null;
            else
                return @"a diagnostic field is too long or not a string";
        }
        [clean addObject:entry];
    }
    out[@"diagnostics"] = clean;
    return nil;
}

NSDictionary *jit_check_page_message(id body, NSString *job, NSString **error) {
    total = 0;
    if (![body isKindOfClass:NSDictionary.class]) {
        *error = @"message is not an object";
        return nil;
    }
    NSDictionary *m = body;
    NSString *type = m[@"t"];
    NSSet *types = [NSSet setWithArray:@[@"ready", @"need", @"progress", @"out", @"result", @"error", @"stats"]];
    if (![type isKindOfClass:NSString.class] || ![types containsObject:type]) {
        *error = @"unknown message type";
        return nil;
    }
    NSMutableDictionary *out = [NSMutableDictionary dictionaryWithObject:type forKey:@"t"];
    BOOL job_message = ![type isEqualToString:@"ready"] && ![type isEqualToString:@"stats"];
    id ident = m[@"id"];
    if (job_message) {
        BOOL untargeted_error = [type isEqualToString:@"error"] && (ident == nil || ident == NSNull.null);
        if (!untargeted_error) {
            if (![ident isKindOfClass:NSString.class] || !jit_valid_id([ident UTF8String])) {
                *error = @"invalid job id";
                return nil;
            }
            if (job == nil || ![ident isEqualToString:job]) {
                *error = @"message for another job";
                return nil;
            }
            out[@"id"] = ident;
        }
    }
    NSString *problem = nil;
    if ([type isEqualToString:@"ready"]) {
        if (![m[@"protocol"] isEqual:@1])
            problem = @"unsupported protocol";
        else
            problem = string_field(m, @"engine", 1024, YES, out);
        out[@"protocol"] = @1;
    } else if ([type isEqualToString:@"stats"]) {
        // Housekeeping replies carry nothing the app uses.
    } else if ([type isEqualToString:@"need"]) {
        id list = m[@"h"];
        if (![list isKindOfClass:NSArray.class] || [list count] > JIT_MAX_ENTRIES)
            problem = @"need.h must be a list of hashes";
        for (id h in list)
            if (problem == nil && !is_hash(h))
                problem = @"need.h holds an invalid hash";
        if (problem == nil)
            out[@"h"] = list;
    } else if ([type isEqualToString:@"progress"]) {
        problem = string_field(m, @"phase", 64, NO, out);
        out[@"n"] = is_number(m[@"n"]) ? m[@"n"] : @0;
    } else if ([type isEqualToString:@"error"]) {
        problem = string_field(m, @"code", 64, NO, out) ?: string_field(m, @"message", 4096, YES, out);
    } else if ([type isEqualToString:@"out"]) {
        id files = m[@"files"];
        if (![files isKindOfClass:NSArray.class] || [files count] > 4096)
            problem = @"out.files must be a list";
        NSMutableArray *clean = [NSMutableArray array];
        for (id f in files) {
            if (problem != nil)
                break;
            if (![f isKindOfClass:NSDictionary.class] || !is_path(f[@"p"]) || !is_hash(f[@"h"]) || !is_number(f[@"n"]) ||
                    [f[@"n"] doubleValue] < 0 || [f[@"n"] doubleValue] > (64 << 20) ||
                    ![f[@"b64"] isKindOfClass:NSString.class] || !budget(f[@"b64"])) {
                problem = @"an output file entry is invalid";
                break;
            }
            NSData *bytes = [[NSData alloc] initWithBase64EncodedString:f[@"b64"] options:0];
            if (bytes == nil || bytes.length != [f[@"n"] unsignedLongLongValue] ||
                    ![jit_sha256_hex(bytes) isEqualToString:f[@"h"]]) {
                problem = @"an output file does not match its size or hash";
                break;
            }
            [clean addObject:@{@"p": f[@"p"], @"h": f[@"h"], @"data": bytes}];
        }
        out[@"files"] = clean;
    } else if ([type isEqualToString:@"result"]) {
        NSSet *statuses = [NSSet setWithArray:@[@"ok", @"timeout", @"cancelled"]];
        if (![statuses containsObject:m[@"status"] ?: @""]) {
            problem = @"unknown result status";
        } else {
            out[@"status"] = m[@"status"];
            id code = m[@"exit_code"];
            if ([m[@"status"] isEqual:@"ok"] && !(is_number(code) && [code doubleValue] == (double) [code intValue] &&
                    [code intValue] >= 0 && [code intValue] <= 255))
                problem = @"exit_code must be an integer from 0 to 255";
            out[@"exit_code"] = is_number(code) ? @([code intValue]) : NSNull.null;
            problem = problem ?: string_field(m, @"stdout", 16 << 20, YES, out);
            problem = problem ?: string_field(m, @"stderr", 16 << 20, YES, out);
            problem = problem ?: string_field(m, @"tool_version", 64, YES, out);
            problem = problem ?: path_list(m, @"misses", 2000, out);
            problem = problem ?: path_list(m, @"outside", 2000, out);
            problem = problem ?: path_list(m, @"removed", 100000, out);
            problem = problem ?: number_dictionary(m, @"timing", out);
            problem = problem ?: number_dictionary(m, @"memory", out);
            problem = problem ?: check_diagnostics(m[@"diagnostics"], out);
            out[@"truncated"] = @([m[@"truncated"] isEqual:@YES]);
            id match = m[@"diagnostics_match_text"];
            out[@"diagnostics_match_text"] = [match isKindOfClass:NSNumber.class] ? @([match boolValue]) : NSNull.null;
            id outputs = m[@"outputs"] ?: @[];
            if (problem == nil && (![outputs isKindOfClass:NSArray.class] || [outputs count] > 100000))
                problem = @"outputs must be a list";
            NSMutableArray *clean = [NSMutableArray array];
            for (id o in (problem == nil ? outputs : @[])) {
                if (![o isKindOfClass:NSDictionary.class] || !is_path(o[@"p"]) || !is_hash(o[@"h"]) || !is_number(o[@"n"])) {
                    problem = @"an output entry is invalid";
                    break;
                }
                [clean addObject:@{@"p": o[@"p"], @"h": o[@"h"], @"n": o[@"n"]}];
            }
            out[@"outputs"] = clean;
        }
    }
    if (problem == nil && total > JIT_MESSAGE_LIMIT)
        problem = @"message too large";
    if (problem != nil) {
        *error = problem;
        return nil;
    }
    return out;
}

#endif
