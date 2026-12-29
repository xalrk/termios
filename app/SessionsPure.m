// The sessions dashboard's pure part; see SessionsPure.h.

#import "SessionsPure.h"
#include <math.h>
#include <string.h>

#define REPLACEMENT 0xFFFD
#define JSON_DEPTH_LIMIT 16
#define ERROR_LIMIT ((NSUInteger) 64 << 10)

// --- Text from the guest ---

static BOOL is_pictograph(UTF32Char c) {
    return (c >= 0x1F000 && c < 0x20000) || (c >= 0x2190 && c <= 0x2BFF);
}

// Characters that are invisible, move text around or break the line.
static BOOL is_hidden(UTF32Char c) {
    if (c < 0x20 || (c >= 0x7F && c <= 0x9F))
        return YES;
    if (c == 0x2028 || c == 0x2029)
        return YES;
    if (c >= 0xD800 && c <= 0xDFFF) // a lone surrogate
        return YES;
    if (c >= 0xE0000 && c <= 0xE007F) // tags
        return YES;
    // Cc and Cf: bidirectional controls and isolates, zero-width
    // characters, the soft hyphen, the byte order mark and the like.
    static NSCharacterSet *controls;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        controls = NSCharacterSet.controlCharacterSet;
    });
    return [controls longCharacterIsMember:c];
}

// The code points of text, surrogate pairs combined.
static NSUInteger code_points(NSString *text, UTF32Char *out, NSUInteger capacity) {
    NSUInteger length = text.length, count = 0;
    for (NSUInteger i = 0; i < length && count < capacity; i++) {
        unichar c = [text characterAtIndex:i];
        UTF32Char point = c;
        if (CFStringIsSurrogateHighCharacter(c) && i + 1 < length &&
                CFStringIsSurrogateLowCharacter([text characterAtIndex:i + 1])) {
            point = CFStringGetLongCharacterForSurrogatePair(c, [text characterAtIndex:i + 1]);
            i++;
        }
        out[count++] = point;
    }
    return count;
}

static void append_point(NSMutableString *text, UTF32Char c) {
    if (c > 0xFFFF) {
        unichar pair[2];
        CFStringGetSurrogatePairForLongCharacter(c, pair);
        CFStringAppendCharacters((__bridge CFMutableStringRef) text, pair, 2);
    } else {
        unichar one = (unichar) c;
        CFStringAppendCharacters((__bridge CFMutableStringRef) text, &one, 1);
    }
}

// Every hidden character replaced; a joiner between two pictographs (an
// emoji sequence) stays. Only the first scan characters are looked at.
static NSString *replace_hidden(NSString *text, NSUInteger scan) {
    NSUInteger capacity = MIN(text.length, scan);
    UTF32Char *points = malloc((capacity + 1) * sizeof(UTF32Char));
    if (points == NULL)
        return @"";
    NSUInteger count = code_points(text, points, capacity);
    NSMutableString *clean = [NSMutableString stringWithCapacity:count];
    for (NSUInteger i = 0; i < count; i++) {
        UTF32Char c = points[i];
        if (c == 0x200D && i > 0 && i + 1 < count && is_pictograph(points[i - 1]) && is_pictograph(points[i + 1]))
            append_point(clean, c);
        else
            append_point(clean, is_hidden(c) ? REPLACEMENT : c);
    }
    free(points);
    return clean;
}

static NSUInteger composed_count(NSString *text) {
    NSUInteger count = 0;
    for (NSUInteger i = 0; i < text.length; count++)
        i = NSMaxRange([text rangeOfComposedCharacterSequenceAtIndex:i]);
    return count;
}

static NSString *clean(id value, NSUInteger limit, BOOL keep_end) {
    if (![value isKindOfClass:NSString.class] || limit == 0)
        return @"";
    NSString *text = value;
    // Enough to fill limit composed characters of up to 8 code units each,
    // and to tell whether there is more.
    NSUInteger scan = limit * 8 + 1;
    if (keep_end && text.length > scan)
        text = [text substringFromIndex:[text rangeOfComposedCharacterSequenceAtIndex:text.length - scan].location];
    text = replace_hidden(text, scan);
    text = [text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceCharacterSet];
    if (composed_count(text) <= limit)
        return text;
    if (limit == 1)
        return @"…";
    if (keep_end) {
        NSUInteger start = text.length, kept = 0;
        while (start > 0 && kept < limit - 1) {
            start = [text rangeOfComposedCharacterSequenceAtIndex:start - 1].location;
            kept++;
        }
        return [@"…" stringByAppendingString:[text substringFromIndex:start]];
    }
    NSUInteger end = 0, kept = 0;
    while (end < text.length && kept < limit - 1) {
        end = NSMaxRange([text rangeOfComposedCharacterSequenceAtIndex:end]);
        kept++;
    }
    return [[text substringToIndex:end] stringByAppendingString:@"…"];
}

NSString *sessions_clean_text(id value, NSUInteger limit) {
    return clean(value, limit, NO);
}

NSString *sessions_clean_path(id value, NSUInteger limit) {
    return clean(value, limit, YES);
}

BOOL sessions_text_has_hidden(NSString *text) {
    return ![replace_hidden(text, text.length) isEqualToString:text];
}

NSString *sessions_isolate(NSString *text) {
    return [NSString stringWithFormat:@"%C%@%C", (unichar) 0x2068, text, (unichar) 0x2069];
}

static BOOL only_characters(NSString *text, NSString *allowed) {
    NSCharacterSet *set = [NSCharacterSet characterSetWithCharactersInString:allowed];
    return [text rangeOfCharacterFromSet:set.invertedSet].location == NSNotFound;
}

#define NAME_CHARACTERS @"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"

BOOL sessions_valid_keep_name(id value) {
    if (![value isKindOfClass:NSString.class])
        return NO;
    NSString *name = value;
    return name.length >= 1 && name.length <= 64 && ![name hasPrefix:@"-"] && ![name hasPrefix:@"_"] &&
            only_characters(name, NAME_CHARACTERS @"_-");
}

BOOL sessions_valid_job_id(id value) {
    if (![value isKindOfClass:NSString.class])
        return NO;
    NSString *identifier = value;
    return identifier.length >= 1 && identifier.length <= 64 &&
            only_characters([identifier substringToIndex:1], NAME_CHARACTERS) &&
            only_characters(identifier, NAME_CHARACTERS @"._-");
}

// --- Sources ---

static id problem_text(NSString **problem, NSString *text) {
    if (problem != NULL)
        *problem = text;
    return nil;
}

static BOOL parse_count(NSString *text, NSUInteger limit, NSUInteger *value) {
    if (text.length == 0 || text.length > 9 || !only_characters(text, @"0123456789"))
        return NO;
    long long number = text.longLongValue;
    if (number < 0 || (unsigned long long) number > limit)
        return NO;
    *value = (NSUInteger) number;
    return YES;
}

NSDictionary<NSString *, NSDictionary *> *sessions_parse_sources(NSData *data, NSString **problem) {
    const char *bytes = data.bytes;
    NSUInteger length = data.length, header = strlen(SESSIONS_SOURCES_HEADER);
    if (length < header || memcmp(bytes, SESSIONS_SOURCES_HEADER, header) != 0)
        return problem_text(problem, @"the input does not start with the sources header");
    NSMutableDictionary *sources = [NSMutableDictionary dictionary];
    NSUInteger at = header;
    while (at < length) {
        const char *line = bytes + at;
        const char *newline = memchr(line, '\n', MIN(length - at, (NSUInteger) 128));
        if (newline == NULL)
            return problem_text(problem, @"a source line is not ended");
        NSString *text = [[NSString alloc] initWithBytes:line length:(NSUInteger) (newline - line)
                encoding:NSASCIIStringEncoding];
        NSArray<NSString *> *fields = [text componentsSeparatedByString:@" "];
        NSUInteger out = 0, err = 0, status = 0;
        if (fields.count != 4 || fields[0].length == 0 || fields[0].length > 16 ||
                !only_characters(fields[0], @"abcdefghijklmnopqrstuvwxyz") ||
                !([fields[1] isEqualToString:@"timeout"] || parse_count(fields[1], 255, &status)) ||
                !parse_count(fields[2], SESSIONS_SOURCE_LIMIT, &out) || !parse_count(fields[3], ERROR_LIMIT, &err))
            return problem_text(problem, @"a source line is not NAME STATUS BYTES BYTES");
        if (sources[fields[0]] != nil)
            return problem_text(problem, [NSString stringWithFormat:@"the source %@ is given twice", fields[0]]);
        at += (NSUInteger) (newline - line) + 1;
        if (length - at < out + err)
            return problem_text(problem, [NSString stringWithFormat:@"the output of %@ is cut short", fields[0]]);
        sources[fields[0]] = @{
            @"status": fields[1],
            @"output": [data subdataWithRange:NSMakeRange(at, out)],
            @"error": [data subdataWithRange:NSMakeRange(at + out, err)],
        };
        at += out + err;
    }
    return sources;
}

static int hex_digit(unsigned char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 :
            -1;
}

// The code unit of the escape \uXXXX at p (length n from p), or -1.
static long json_escape_unit(const unsigned char *p, NSUInteger n) {
    if (n < 6 || p[0] != '\\' || p[1] != 'u')
        return -1;
    long unit = 0;
    for (int k = 2; k < 6; k++) {
        int digit = hex_digit(p[k]);
        if (digit < 0)
            return -1;
        unit = unit * 16 + digit;
    }
    return unit;
}

// JSON text with every \u escape of a lone surrogate (as Python writes for a
// file name that is not UTF-8) replaced by �, which has the same length:
// the parser refuses the whole text over one of them.
static NSData *paired_escapes(NSData *data) {
    const unsigned char *p = data.bytes;
    NSUInteger n = data.length;
    NSMutableData *fixed = nil;
    for (NSUInteger i = 0; i < n; i++) {
        if (p[i] != '\\')
            continue;
        long unit = json_escape_unit(p + i, n - i);
        if (unit < 0xD800 || unit > 0xDFFF) {
            i++; // the escaped character, a backslash among them
            continue;
        }
        long next = unit <= 0xDBFF ? json_escape_unit(p + i + 6, n - i - 6) : -1;
        if (next >= 0xDC00 && next <= 0xDFFF) {
            i += 11; // a pair
            continue;
        }
        if (fixed == nil)
            fixed = [data mutableCopy];
        [fixed replaceBytesInRange:NSMakeRange(i, 6) withBytes:"\\uFFFD"];
        i += 5;
    }
    return fixed ?: data;
}

// UTF-8 with every invalid sequence replaced by U+FFFD, checked byte by byte
// (overlong forms, encoded surrogates and code points past U+10FFFF are
// invalid), then with lone surrogate escapes replaced too.
static NSData *valid_utf8(NSData *data) {
    const unsigned char *p = data.bytes;
    NSUInteger n = data.length, run = 0; // valid bytes from run on are not copied yet
    NSMutableData *fixed = nil;
    static const unsigned char replacement[] = {0xEF, 0xBF, 0xBD};
    for (NSUInteger i = 0; i < n;) {
        unsigned char c = p[i];
        NSUInteger need = 0;
        unsigned char low = 0x80, high = 0xBF;
        if (c < 0x80) {
            i++;
            continue;
        } else if (c >= 0xC2 && c <= 0xDF) {
            need = 1;
        } else if (c >= 0xE0 && c <= 0xEF) {
            need = 2;
            if (c == 0xE0)
                low = 0xA0;
            if (c == 0xED)
                high = 0x9F;
        } else if (c >= 0xF0 && c <= 0xF4) {
            need = 3;
            if (c == 0xF0)
                low = 0x90;
            if (c == 0xF4)
                high = 0x8F;
        }
        BOOL ok = need > 0;
        for (NSUInteger k = 1; ok && k <= need; k++) {
            if (i + k >= n) {
                ok = NO;
                break;
            }
            unsigned char d = p[i + k];
            if (k == 1 ? (d < low || d > high) : (d < 0x80 || d > 0xBF))
                ok = NO;
        }
        if (ok) {
            i += need + 1;
            continue;
        }
        if (fixed == nil)
            fixed = [NSMutableData dataWithCapacity:n + 16];
        [fixed appendBytes:p + run length:i - run];
        [fixed appendBytes:replacement length:sizeof(replacement)];
        i++;
        run = i;
    }
    if (fixed != nil)
        [fixed appendBytes:p + run length:n - run];
    return paired_escapes(fixed ?: data);
}

// Whether arrays and objects nest at most limit deep (strings skipped).
static BOOL json_depth_ok(NSData *data, int limit) {
    const char *p = data.bytes;
    int depth = 0;
    BOOL in_string = NO;
    for (NSUInteger i = 0; i < data.length; i++) {
        char c = p[i];
        if (in_string) {
            if (c == '\\')
                i++;
            else if (c == '"')
                in_string = NO;
        } else if (c == '"') {
            in_string = YES;
        } else if (c == '[' || c == '{') {
            if (++depth > limit)
                return NO;
        } else if (c == ']' || c == '}') {
            depth--;
        }
    }
    return YES;
}

static NSArray *json_array(NSData *json, NSString **problem) {
    if (json.length == 0)
        return problem_text(problem, @"no output");
    if (json.length > SESSIONS_SOURCE_LIMIT)
        return problem_text(problem, @"the output is too long");
    NSData *data = valid_utf8(json);
    if (!json_depth_ok(data, JSON_DEPTH_LIMIT))
        return problem_text(problem, @"the output nests too deep");
    NSError *error = nil;
    id object = [NSJSONSerialization JSONObjectWithData:data options:0 error:&error];
    if (![object isKindOfClass:NSArray.class])
        return problem_text(problem, object == nil ? @"the output is not JSON" : @"the output is not a JSON array");
    return object;
}

static BOOL is_text(id value) {
    return [value isKindOfClass:NSString.class];
}

// true and false in JSON, and @YES and @NO.
static BOOL is_bool(id value) {
    return value != nil && CFGetTypeID((__bridge CFTypeRef) value) == CFBooleanGetTypeID();
}

static NSNumber *time_value(id value) {
    if (![value isKindOfClass:NSNumber.class] || is_bool(value))
        return nil;
    double number = [value doubleValue];
    return isfinite(number) && number >= 0 && number < 1e11 ? @(floor(number)) : nil;
}

static NSNumber *count_value(id value) {
    if (![value isKindOfClass:NSNumber.class] || is_bool(value))
        return nil;
    double number = [value doubleValue];
    return isfinite(number) && number >= 0 && number <= 4294967295.0 ? @((long long) number) : nil;
}

static void put(NSMutableDictionary *row, NSString *key, id value) {
    if (value != nil)
        row[key] = value;
}

NSArray<NSDictionary *> *sessions_kept_rows(NSData *json, NSString **problem) {
    NSArray *list = json_array(json, problem);
    return list != nil ? sessions_kept_list(list) : nil;
}

NSArray<NSDictionary *> *sessions_kept_list(id list) {
    NSMutableArray *rows = [NSMutableArray array];
    if (![list isKindOfClass:NSArray.class])
        return rows;
    for (id entry in list) {
        if (rows.count >= SESSIONS_ROW_LIMIT)
            break;
        if (![entry isKindOfClass:NSDictionary.class] || !sessions_valid_keep_name(entry[@"name"]))
            continue;
        NSString *state = entry[@"state"];
        if (!is_text(state) || ![@[@"alive", @"stopped", @"ended"] containsObject:state])
            state = @"unknown";
        NSMutableDictionary *row = [@{
            @"name": entry[@"name"],
            @"state": state,
            @"warm": @((BOOL) (is_bool(entry[@"warm"]) && [entry[@"warm"] boolValue])),
            @"directory": sessions_clean_path(entry[@"directory"], SESSIONS_PATH_CHARS),
            @"command": sessions_clean_text(entry[@"command"], SESSIONS_COMMAND_CHARS),
        } mutableCopy];
        if (is_bool(entry[@"attached"]))
            row[@"attached"] = entry[@"attached"];
        if (is_bool(entry[@"readable"]))
            row[@"readable"] = entry[@"readable"];
        if (is_text(entry[@"resume"]) && [entry[@"resume"] length] > 0)
            row[@"resume"] = sessions_clean_text(entry[@"resume"], SESSIONS_COMMAND_CHARS);
        put(row, @"last_seen", time_value(entry[@"last_seen"]));
        put(row, @"last_output", time_value(entry[@"last_output"]));
        // Waiting for you (termios keep waiting): only a running program.
        if ([state isEqual:@"alive"] && is_bool(entry[@"waiting"]) && [entry[@"waiting"] boolValue]) {
            row[@"waiting"] = @YES;
            row[@"waiting_text"] = is_text(entry[@"waiting_text"]) ?
                    sessions_clean_text(entry[@"waiting_text"], SESSIONS_WAITING_CHARS) : @"";
            put(row, @"waiting_since", time_value(entry[@"waiting_since"]));
        }
        [rows addObject:row];
    }
    return rows;
}

NSArray<NSDictionary *> *sessions_job_rows(NSData *json, NSString **problem) {
    NSArray *list = json_array(json, problem);
    return list != nil ? sessions_job_list(list) : nil;
}

NSArray<NSDictionary *> *sessions_job_list(id list) {
    NSMutableArray *rows = [NSMutableArray array];
    if (![list isKindOfClass:NSArray.class])
        return rows;
    for (id entry in list) {
        if (rows.count >= SESSIONS_ROW_LIMIT)
            break;
        if (![entry isKindOfClass:NSDictionary.class] || !sessions_valid_job_id(entry[@"id"]))
            continue;
        NSMutableDictionary *row = [@{
            @"id": entry[@"id"],
            @"state": sessions_clean_text(entry[@"state"], 24),
            @"command": sessions_clean_text(entry[@"command"], SESSIONS_COMMAND_CHARS),
        } mutableCopy];
        for (NSString *key in @[@"label", @"origin", @"class", @"started", @"accepted", @"mtime"]) {
            if (is_text(entry[key]) && [entry[key] length] > 0)
                row[key] = sessions_clean_text(entry[key], [key isEqualToString:@"label"] ? SESSIONS_TITLE_CHARS : 64);
        }
        if (is_bool(entry[@"cancel_requested"]))
            row[@"cancel_requested"] = entry[@"cancel_requested"];
        [rows addObject:row];
    }
    return rows;
}

NSArray<NSDictionary *> *sessions_busy_rows(id busy) {
    NSMutableArray *rows = [NSMutableArray array];
    if (![busy isKindOfClass:NSArray.class])
        return rows;
    for (id entry in busy) {
        if (rows.count >= SESSIONS_ROW_LIMIT)
            break;
        if (![entry isKindOfClass:NSDictionary.class] || count_value(entry[@"id"]) == nil)
            continue;
        NSMutableDictionary *row = [@{
            @"id": count_value(entry[@"id"]),
            @"label": sessions_clean_text(entry[@"label"], SESSIONS_TITLE_CHARS),
        } mutableCopy];
        put(row, @"seconds", count_value(entry[@"seconds"]));
        put(row, @"progress", count_value(entry[@"progress"]));
        put(row, @"pid", count_value(entry[@"pid"]));
        [rows addObject:row];
    }
    return rows;
}

NSArray<NSDictionary *> *sessions_session_rows(id sessions) {
    NSMutableArray *rows = [NSMutableArray array];
    if (![sessions isKindOfClass:NSArray.class])
        return rows;
    for (id entry in sessions) {
        if (rows.count >= SESSIONS_ROW_LIMIT)
            break;
        if (![entry isKindOfClass:NSDictionary.class] || count_value(entry[@"id"]) == nil)
            continue;
        NSMutableDictionary *row = [@{
            @"id": count_value(entry[@"id"]),
            @"title": sessions_clean_text(entry[@"title"], SESSIONS_TITLE_CHARS),
            @"active": @((BOOL) (is_bool(entry[@"active"]) && [entry[@"active"] boolValue])),
        } mutableCopy];
        if (is_text(entry[@"program"]) && [entry[@"program"] length] > 0)
            row[@"program"] = sessions_clean_text(entry[@"program"], 32);
        if (is_text(entry[@"directory"]) && [entry[@"directory"] length] > 0)
            row[@"directory"] = sessions_clean_path(entry[@"directory"], SESSIONS_PATH_CHARS);
        if (is_text(entry[@"state"]) && [@[@"prompt", @"running"] containsObject:entry[@"state"]])
            row[@"state"] = entry[@"state"];
        if (is_text(entry[@"attention"]) && [entry[@"attention"] length] > 0)
            row[@"attention"] = sessions_clean_text(entry[@"attention"], SESSIONS_TITLE_CHARS);
        put(row, @"pid", count_value(entry[@"pid"]));
        put(row, @"program_pid", count_value(entry[@"program_pid"]));
        put(row, @"idle_seconds", count_value(entry[@"idle_seconds"]));
        [rows addObject:row];
    }
    return rows;
}

static NSString *last_line(NSData *data) {
    NSString *text = [[NSString alloc] initWithData:valid_utf8(data) encoding:NSUTF8StringEncoding] ?: @"";
    for (NSString *line in [text componentsSeparatedByString:@"\n"].reverseObjectEnumerator) {
        NSString *clean_line = sessions_clean_text(line, SESSIONS_LINE_CHARS);
        if (clean_line.length > 0)
            return clean_line;
    }
    return @"";
}

NSDictionary *sessions_source_result(NSString *kind, NSDictionary *frame, NSArray<NSDictionary *> **rows) {
    *rows = @[];
    NSString *tool = [kind isEqualToString:@"keep"] ? @"termios-keep" : @"termios-job";
    if (frame == nil)
        return @{@"state": @"absent", @"detail": @"not asked"};
    NSString *status = frame[@"status"];
    NSString *message = last_line(frame[@"error"]);
    if ([status isEqualToString:@"timeout"])
        return @{@"state": @"timeout", @"detail": [tool stringByAppendingString:@" did not answer in time"]};
    if ([status isEqualToString:@"127"] || [status isEqualToString:@"126"])
        return @{@"state": @"missing", @"detail": message.length > 0 ? message :
                [tool stringByAppendingString:@" is not installed"]};
    if (![status isEqualToString:@"0"])
        return @{@"state": @"failed", @"detail": message.length > 0 ? message :
                [NSString stringWithFormat:@"%@ exited with status %@", tool, status]};
    NSString *problem = nil;
    NSArray *parsed = [kind isEqualToString:@"keep"] ? sessions_kept_rows(frame[@"output"], &problem) :
            sessions_job_rows(frame[@"output"], &problem);
    if (parsed == nil)
        return @{@"state": @"invalid", @"detail": [NSString stringWithFormat:@"%@: %@", tool, problem]};
    *rows = parsed;
    return @{@"state": @"ok", @"detail": @""};
}

NSDictionary *sessions_report(NSArray *sessions, NSArray *busy, NSDictionary<NSString *, NSDictionary *> *sources,
        NSTimeInterval now) {
    NSArray<NSDictionary *> *kept = nil, *jobs = nil;
    NSDictionary *keep_state = sessions_source_result(@"keep", sources[@"keep"], &kept);
    NSDictionary *job_state = sessions_source_result(@"jobs", sources[@"jobs"], &jobs);
    return @{
        @"format": SESSIONS_FORMAT,
        @"time": @(floor(now)),
        @"sessions": sessions_session_rows(sessions),
        @"busy": sessions_busy_rows(busy),
        @"kept": kept,
        @"jobs": jobs,
        @"sources": @{@"keep": keep_state, @"jobs": job_state},
    };
}

static NSDictionary *clean_source_state(id value) {
    NSDictionary *source = [value isKindOfClass:NSDictionary.class] ? value : @{};
    NSString *state = source[@"state"];
    if (!is_text(state) || ![@[@"ok", @"timeout", @"missing", @"failed", @"invalid", @"absent"] containsObject:state])
        state = @"invalid";
    return @{@"state": state, @"detail": sessions_clean_text(source[@"detail"], SESSIONS_LINE_CHARS)};
}

NSDictionary *sessions_parse_report(NSData *json, NSString **problem) {
    if (json.length == 0 || json.length > 4 * SESSIONS_SOURCE_LIMIT)
        return problem_text(problem, json.length == 0 ? @"no output" : @"the output is too long");
    NSData *data = valid_utf8(json);
    if (!json_depth_ok(data, JSON_DEPTH_LIMIT))
        return problem_text(problem, @"the output nests too deep");
    id object = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if (![object isKindOfClass:NSDictionary.class] || ![object[@"format"] isEqual:SESSIONS_FORMAT])
        return problem_text(problem, @"the output is not a termios sessions report");
    NSDictionary *sources = [object[@"sources"] isKindOfClass:NSDictionary.class] ? object[@"sources"] : @{};
    return @{
        @"format": SESSIONS_FORMAT,
        @"time": time_value(object[@"time"]) ?: @0,
        @"sessions": sessions_session_rows(object[@"sessions"]),
        @"busy": sessions_busy_rows(object[@"busy"]),
        @"kept": sessions_kept_list(object[@"kept"]),
        @"jobs": sessions_job_list(object[@"jobs"]),
        @"sources": @{@"keep": clean_source_state(sources[@"keep"]), @"jobs": clean_source_state(sources[@"jobs"])},
    };
}

// --- The table ---

NSString *sessions_age_text(double seconds) {
    if (!isfinite(seconds) || seconds < 0)
        return @"-";
    if (seconds < 5)
        return @"now";
    if (seconds < 60)
        return [NSString stringWithFormat:@"%d s", (int) seconds];
    if (seconds < 3600)
        return [NSString stringWithFormat:@"%d min", (int) (seconds / 60)];
    if (seconds < 86400 * 2)
        return [NSString stringWithFormat:@"%d h", (int) (seconds / 3600)];
    return [NSString stringWithFormat:@"%d d", (int) (seconds / 86400)];
}

// Text cut to width characters and padded with spaces to it.
static NSString *cell(id text, NSUInteger width) {
    NSString *cut = sessions_clean_text(text, width);
    NSUInteger count = composed_count(cut);
    return count >= width ? cut : [cut stringByPaddingToLength:cut.length + width - count withString:@" "
            startingAtIndex:0];
}

// The cells of one line, without the padding at its end.
static void line(NSMutableString *out, NSArray *cells) {
    NSString *text = [cells componentsJoinedByString:@" "];
    NSUInteger end = text.length;
    while (end > 0 && [text characterAtIndex:end - 1] == ' ')
        end--;
    [out appendFormat:@"%@\n", [text substringToIndex:end]];
}

static NSString *age_since(NSDictionary *report, id when) {
    NSNumber *time = time_value(when);
    return time != nil ? sessions_age_text([report[@"time"] doubleValue] - time.doubleValue) : @"-";
}

NSString *sessions_table(NSDictionary *report) {
    NSMutableString *out = [NSMutableString string];
    NSArray *sessions = report[@"sessions"];
    [out appendString:@"SESSIONS\n"];
    if ([sessions count] == 0)
        [out appendString:@"  none\n"];
    else
        line(out, @[@" ", cell(@"#", 3), cell(@"TITLE", 24), cell(@"PROGRAM", 12), cell(@"IDLE", 7), @"DIRECTORY"]);
    for (NSDictionary *row in sessions) {
        NSNumber *idle = row[@"idle_seconds"];
        line(out, @[@" ", cell([row[@"id"] stringValue], 3), cell(row[@"title"], 24), cell(row[@"program"] ?: @"-", 12),
                cell(idle != nil ? sessions_age_text(idle.doubleValue) : @"-", 7),
                sessions_clean_path(row[@"directory"] ?: @"-", 40)]);
    }
    NSArray *kept = report[@"kept"];
    NSDictionary *sources = report[@"sources"];
    [out appendString:@"\nKEPT PROGRAMS\n"];
    NSDictionary *keep_state = sources[@"keep"];
    if (![keep_state[@"state"] isEqualToString:@"ok"])
        [out appendFormat:@"  (%@)\n", sessions_clean_text(keep_state[@"detail"], SESSIONS_LINE_CHARS)];
    else if (kept.count == 0)
        [out appendString:@"  none\n"];
    else
        line(out, @[@" ", cell(@"NAME", 16), cell(@"STATE", 13), cell(@"ATTACHED", 8), cell(@"OUTPUT", 7),
                @"DIRECTORY"]);
    for (NSDictionary *row in kept) {
        NSString *state = [row[@"warm"] boolValue] ? [row[@"state"] stringByAppendingString:@",warm"] : row[@"state"];
        NSString *attached = row[@"attached"] == nil ? @"-" : [row[@"attached"] boolValue] ? @"yes" : @"no";
        line(out, @[@" ", cell(row[@"name"], 16), cell(state, 13), cell(attached, 8),
                cell(age_since(report, row[@"last_output"]), 7), sessions_clean_path(row[@"directory"], 40)]);
        if ([row[@"waiting"] boolValue]) {
            NSString *text = row[@"waiting_text"];
            [out appendFormat:@"  %@ waiting for you%@\n", [@"" stringByPaddingToLength:16 withString:@" " startingAtIndex:0],
                    [text length] > 0 ? [@": " stringByAppendingString:text] : @""];
        }
    }
    NSArray *jobs = report[@"jobs"];
    [out appendString:@"\nJOBS\n"];
    NSDictionary *job_state = sources[@"jobs"];
    if (![job_state[@"state"] isEqualToString:@"ok"])
        [out appendFormat:@"  (%@)\n", sessions_clean_text(job_state[@"detail"], SESSIONS_LINE_CHARS)];
    else if (jobs.count == 0)
        [out appendString:@"  none\n"];
    else
        line(out, @[@" ", cell(@"ID", 24), cell(@"STATE", 10), cell(@"STARTED", 20), @"LABEL"]);
    for (NSDictionary *row in jobs)
        line(out, @[@" ", cell(row[@"id"], 24), cell(row[@"state"], 10), cell(row[@"started"] ?: @"-", 20),
                sessions_clean_text(row[@"label"] ?: row[@"command"], 40)]);
    NSArray *busy = report[@"busy"];
    [out appendString:@"\nBUSY\n"];
    if ([busy count] == 0)
        [out appendString:@"  none\n"];
    else
        line(out, @[@" ", cell(@"ID", 5), cell(@"FOR", 7), @"LABEL"]);
    for (NSDictionary *row in busy) {
        NSNumber *seconds = row[@"seconds"];
        line(out, @[@" ", cell([row[@"id"] stringValue], 5),
                cell(seconds != nil ? sessions_age_text(seconds.doubleValue) : @"-", 7),
                sessions_clean_text(row[@"label"], 50)]);
    }
    return out;
}

// --- Job output ---

NSArray<NSString *> *sessions_last_lines(NSString *text, NSUInteger count, NSUInteger width) {
    if (![text isKindOfClass:NSString.class] || count == 0)
        return @[];
    // Only the end is shown, so only the end is read.
    if (text.length > 64 * 1024)
        text = [text substringFromIndex:[text rangeOfComposedCharacterSequenceAtIndex:text.length - 64 * 1024].location];
    static NSRegularExpression *escapes;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        // CSI and OSC sequences: colours, titles and cursor movement.
        escapes = [NSRegularExpression regularExpressionWithPattern:
                @"\\x1b\\[[0-?]*[ -/]*[@-~]|\\x1b\\][^\\x07\\x1b]*(\\x07|\\x1b\\\\)?|\\x1b[@-Z\\\\-_]"
                options:0 error:nil];
    });
    text = [escapes stringByReplacingMatchesInString:text options:0 range:NSMakeRange(0, text.length) withTemplate:@""];
    text = [text stringByReplacingOccurrencesOfString:@"\r\n" withString:@"\n"];
    text = [text stringByReplacingOccurrencesOfString:@"\t" withString:@"    "];
    NSMutableArray<NSString *> *lines = [NSMutableArray array];
    for (NSString *raw in [text componentsSeparatedByString:@"\n"]) {
        // A carriage return redraws the line: what follows the last one shows.
        NSString *shown = [raw componentsSeparatedByString:@"\r"].lastObject;
        [lines addObject:sessions_clean_text(shown, width)];
    }
    while (lines.count > 0 && lines.lastObject.length == 0)
        [lines removeLastObject];
    if (lines.count > count)
        [lines removeObjectsInRange:NSMakeRange(0, lines.count - count)];
    return lines;
}

// --- The widgets' snapshot ---

static NSString *widget_state(NSString *state) {
    if ([state isEqual:@"alive"])
        return @"running";
    if ([state isEqual:@"stopped"] || [state isEqual:@"ended"])
        return state;
    return @"unknown";
}

// At most WIDGET_SNAPSHOT_MARKS combining marks on each character: a pile of
// them would draw over the labels around the line.
static NSString *widget_bounded_marks(NSString *sequence) {
    NSData *scalars = [sequence dataUsingEncoding:NSUTF32LittleEndianStringEncoding];
    if (scalars == nil || scalars.length <= 4 * (WIDGET_SNAPSHOT_MARKS + 1))
        return sequence;
    NSCharacterSet *marks = NSCharacterSet.nonBaseCharacterSet;
    const uint32_t *scalar = scalars.bytes;
    NSUInteger count = scalars.length / 4, seen = 0;
    NSMutableData *kept = [NSMutableData dataWithCapacity:scalars.length];
    for (NSUInteger i = 0; i < count; i++) {
        uint32_t value = CFSwapInt32LittleToHost(scalar[i]);
        if ([marks longCharacterIsMember:value] && ++seen > WIDGET_SNAPSHOT_MARKS)
            continue;
        uint32_t little = CFSwapInt32HostToLittle(value);
        [kept appendBytes:&little length:4];
    }
    return [[NSString alloc] initWithData:kept encoding:NSUTF32LittleEndianStringEncoding] ?: @"";
}

NSString *widget_snapshot_clean_line(NSString *line, NSUInteger limit) {
    if (![line isKindOfClass:NSString.class] || limit == 0)
        return @"";
    // Enough for limit composed characters of up to 8 code units each.
    NSUInteger scan = limit * 8 + 1;
    line = [line stringByReplacingOccurrencesOfString:@"\t" withString:@"    "];
    NSString *visible = [replace_hidden(line, scan) stringByReplacingOccurrencesOfString:@"\uFFFD" withString:@""];
    NSMutableString *cut = [NSMutableString string];
    NSUInteger end = 0, kept = 0;
    while (end < visible.length && kept < limit) {
        NSRange sequence = [visible rangeOfComposedCharacterSequenceAtIndex:end];
        [cut appendString:widget_bounded_marks([visible substringWithRange:sequence])];
        end = NSMaxRange(sequence);
        kept++;
    }
    NSRange trailing = [cut rangeOfCharacterFromSet:[NSCharacterSet.whitespaceCharacterSet invertedSet]
                                            options:NSBackwardsSearch];
    return trailing.location == NSNotFound ? @"" : [cut substringToIndex:NSMaxRange(trailing)];
}

NSArray<NSString *> *widget_snapshot_lines(NSString *screen, NSUInteger count) {
    if (![screen isKindOfClass:NSString.class] || count == 0)
        return @[];
    // Only the end is shown, so only the end is read.
    if (screen.length > 64 * 1024)
        screen = [screen substringFromIndex:[screen rangeOfComposedCharacterSequenceAtIndex:screen.length - 64 * 1024].location];
    static NSRegularExpression *escapes;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        escapes = [NSRegularExpression regularExpressionWithPattern:
                @"\\x1b\\[[0-?]*[ -/]*[@-~]|\\x1b\\][^\\x07\\x1b]*(\\x07|\\x1b\\\\)?|\\x1b[@-Z\\\\-_]"
                options:0 error:nil];
    });
    screen = [escapes stringByReplacingMatchesInString:screen options:0 range:NSMakeRange(0, screen.length)
                                          withTemplate:@""];
    screen = [screen stringByReplacingOccurrencesOfString:@"\r\n" withString:@"\n"];
    NSMutableArray<NSString *> *lines = [NSMutableArray array];
    for (NSString *raw in [screen componentsSeparatedByString:@"\n"]) {
        NSString *shown = [raw componentsSeparatedByString:@"\r"].lastObject;
        [lines addObject:widget_snapshot_clean_line(shown, WIDGET_SNAPSHOT_LINE_CHARS)];
    }
    while (lines.count > 0 && lines.lastObject.length == 0)
        [lines removeLastObject];
    if (lines.count > count)
        [lines removeObjectsInRange:NSMakeRange(0, lines.count - count)];
    return lines;
}

static NSMutableDictionary *widget_snapshot_base(BOOL text, NSTimeInterval generated) {
    return [@{
        @"format": WIDGET_SNAPSHOT_FORMAT,
        @"generated": @(isfinite(generated) && generated > 0 ? floor(generated) : 0),
        @"text": @(text),
    } mutableCopy];
}

NSData *widget_snapshot_data(NSDictionary *snapshot) {
    return [NSJSONSerialization dataWithJSONObject:snapshot options:NSJSONWritingSortedKeys error:nil] ?: [NSData data];
}

NSDictionary *widget_snapshot(NSArray<NSDictionary *> *kept, NSDictionary<NSString *, NSString *> *screens, BOOL text,
        NSTimeInterval generated) {
    NSMutableArray<NSMutableDictionary *> *sessions = [NSMutableArray array];
    NSMutableSet<NSString *> *names = [NSMutableSet set];
    for (NSDictionary *row in [kept isKindOfClass:NSArray.class] ? kept : @[]) {
        if (sessions.count >= WIDGET_SNAPSHOT_SESSIONS)
            break;
        // The first row of a name counts; the list is the guest's.
        if (![row isKindOfClass:NSDictionary.class] || !sessions_valid_keep_name(row[@"name"]) ||
                [names containsObject:row[@"name"]])
            continue;
        [names addObject:row[@"name"]];
        NSString *state = widget_state(row[@"state"]);
        NSMutableDictionary *session = [@{
            @"name": row[@"name"],
            @"state": state,
            @"attached": @((BOOL) ([state isEqual:@"running"] && is_bool(row[@"attached"]) && [row[@"attached"] boolValue])),
        } mutableCopy];
        put(session, @"last_output", time_value(row[@"last_output"]));
        // Waiting for you: shown always; the question is text from the
        // program, so only with the setting on, as the lines are.
        if ([state isEqual:@"running"] && is_bool(row[@"waiting"]) && [row[@"waiting"] boolValue]) {
            session[@"waiting"] = @YES;
            if (text && is_text(row[@"waiting_text"]) && [row[@"waiting_text"] length] > 0)
                session[@"waiting_text"] = widget_snapshot_clean_line(row[@"waiting_text"], WIDGET_SNAPSHOT_LINE_CHARS);
        }
        NSString *screen = [screens isKindOfClass:NSDictionary.class] ? screens[row[@"name"]] : nil;
        if (text && [state isEqual:@"running"] && [screen isKindOfClass:NSString.class])
            session[@"lines"] = widget_snapshot_lines(screen, WIDGET_SNAPSHOT_LINES);
        [sessions addObject:session];
    }
    NSMutableDictionary *snapshot = widget_snapshot_base(text, generated);
    snapshot[@"sessions"] = sessions;
    // Over the size limit: lines go, the last program's first.
    for (NSInteger i = (NSInteger) sessions.count - 1;
            i >= 0 && widget_snapshot_data(snapshot).length > WIDGET_SNAPSHOT_BYTES; i--) {
        NSMutableArray *lines = [sessions[(NSUInteger) i][@"lines"] mutableCopy];
        while (lines.count > 0 && widget_snapshot_data(snapshot).length > WIDGET_SNAPSHOT_BYTES) {
            [lines removeObjectAtIndex:0];
            sessions[(NSUInteger) i][@"lines"] = [lines copy];
        }
    }
    // Still over (long questions with many marks): the questions go too.
    for (NSInteger i = (NSInteger) sessions.count - 1;
            i >= 0 && widget_snapshot_data(snapshot).length > WIDGET_SNAPSHOT_BYTES; i--)
        [sessions[(NSUInteger) i] removeObjectForKey:@"waiting_text"];
    return snapshot;
}

NSDictionary *widget_snapshot_stopped(NSDictionary *snapshot, NSTimeInterval generated) {
    NSMutableDictionary *stopped = widget_snapshot_base([snapshot[@"text"] boolValue], generated);
    NSMutableArray *sessions = [NSMutableArray array];
    for (NSDictionary *session in snapshot[@"sessions"]) {
        NSMutableDictionary *copy = [session mutableCopy];
        if ([copy[@"state"] isEqual:@"running"]) {
            copy[@"state"] = @"stopped";
            copy[@"attached"] = @NO;
            [copy removeObjectForKey:@"lines"];
            [copy removeObjectForKey:@"waiting"];
            [copy removeObjectForKey:@"waiting_text"];
        }
        [sessions addObject:copy];
    }
    stopped[@"sessions"] = sessions;
    return stopped;
}

// What a widget draws: the snapshot without its time and without the
// programs' last output times (which only the Live Activity uses).
NSDictionary *widget_snapshot_without_text(NSDictionary *snapshot) {
    NSMutableArray *sessions = [NSMutableArray array];
    for (NSDictionary *session in snapshot[@"sessions"]) {
        NSMutableDictionary *copy = [session mutableCopy];
        [copy removeObjectForKey:@"lines"];
        [copy removeObjectForKey:@"waiting_text"];
        [sessions addObject:copy];
    }
    NSMutableDictionary *copy = [snapshot mutableCopy];
    copy[@"sessions"] = sessions;
    copy[@"text"] = @NO;
    return copy;
}

static NSDictionary *widget_shown(NSDictionary *snapshot) {
    NSMutableDictionary *shown = [snapshot mutableCopy];
    [shown removeObjectForKey:@"generated"];
    NSMutableArray *sessions = [NSMutableArray array];
    for (id session in [snapshot[@"sessions"] isKindOfClass:NSArray.class] ? snapshot[@"sessions"] : @[]) {
        if ([session isKindOfClass:NSDictionary.class]) {
            NSMutableDictionary *copy = [session mutableCopy];
            [copy removeObjectForKey:@"last_output"];
            [sessions addObject:copy];
        } else {
            [sessions addObject:session];
        }
    }
    shown[@"sessions"] = sessions;
    return shown;
}

BOOL widget_snapshot_same(NSDictionary *a, NSDictionary *b) {
    if (a == nil || b == nil)
        return a == b;
    return [widget_snapshot_data(widget_shown(a)) isEqualToData:widget_snapshot_data(widget_shown(b))];
}

static BOOL widget_time_valid(id value) {
    return [value isKindOfClass:NSNumber.class] && !is_bool(value) && isfinite([value doubleValue]) &&
            [value doubleValue] >= 0 && [value doubleValue] < 1e11;
}

NSDictionary *widget_snapshot_checked(id object) {
    if (![object isKindOfClass:NSDictionary.class] || ![object[@"format"] isEqual:WIDGET_SNAPSHOT_FORMAT] ||
            !widget_time_valid(object[@"generated"]) || !is_bool(object[@"text"]) ||
            ![object[@"sessions"] isKindOfClass:NSArray.class] ||
            [object[@"sessions"] count] > WIDGET_SNAPSHOT_SESSIONS)
        return nil;
    NSSet *states = [NSSet setWithArray:@[@"running", @"stopped", @"ended", @"unknown"]];
    NSMutableSet *names = [NSMutableSet set];
    for (NSDictionary *session in object[@"sessions"]) {
        if (![session isKindOfClass:NSDictionary.class] || !sessions_valid_keep_name(session[@"name"]) ||
                [names containsObject:session[@"name"]] || ![states containsObject:session[@"state"]] ||
                !is_bool(session[@"attached"]) ||
                (session[@"last_output"] != nil && !widget_time_valid(session[@"last_output"])))
            return nil;
        id waiting = session[@"waiting"], waiting_text = session[@"waiting_text"];
        if ((waiting != nil && (!is_bool(waiting) || ![waiting boolValue] || ![session[@"state"] isEqual:@"running"])) ||
                (waiting_text != nil && (waiting == nil || ![waiting_text isKindOfClass:NSString.class] ||
                ![widget_snapshot_clean_line(waiting_text, WIDGET_SNAPSHOT_LINE_CHARS) isEqualToString:waiting_text])))
            return nil;
        // Text only with the setting on.
        if (![object[@"text"] boolValue] && (waiting_text != nil || session[@"lines"] != nil))
            return nil;
        [names addObject:session[@"name"]];
        id lines = session[@"lines"];
        if (lines == nil)
            continue;
        if (![lines isKindOfClass:NSArray.class] || [lines count] > WIDGET_SNAPSHOT_LINES)
            return nil;
        for (id line in lines) {
            if (![line isKindOfClass:NSString.class] ||
                    ![widget_snapshot_clean_line(line, WIDGET_SNAPSHOT_LINE_CHARS) isEqualToString:line])
                return nil;
        }
    }
    return object;
}
