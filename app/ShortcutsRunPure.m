// The parts of the Shortcuts actions that need neither the guest nor UIKit:
// checking requests, building argv and the environment, exit statuses, text
// and output collection. Tested by tests/guest-commands/unit.m.

#import "ShortcutsRun.h"
#include <errno.h>
#include <poll.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

NSErrorDomain const TermiosRunErrorDomain = @"dev.termios.shortcuts";

// Run Script File runs the file itself when it is executable, so its #! line
// counts, and with sh otherwise. The path and arguments are positional
// parameters of this fixed text, never part of it.
static NSString *const kScriptLauncher =
        @"if [ -x \"$0\" ] && [ ! -d \"$0\" ]; then exec \"$0\" \"$@\"; fi; exec /bin/sh \"$0\" \"$@\"";

// Changes to the working directory before the command of the other arguments
// runs. The new process does it, so that a folder whose file system does not
// answer holds up that process and its time limit, not the app.
static NSString *const kDirectoryLauncher =
        @"cd -- \"$1\" 2>/dev/null || { echo \"The working directory $1 cannot be opened in Linux.\" >&2; exit 1; }; "
         "shift; exec \"$@\"";

@implementation TermiosRunRequest {
    atomic_bool _cancelled;
}
- (instancetype)init {
    if (self = [super init]) {
        _arguments = @[];
        atomic_init(&_cancelled, false);
    }
    return self;
}
- (void)cancel {
    atomic_store(&_cancelled, true);
}
- (BOOL)cancelled {
    return atomic_load(&_cancelled);
}
@end

@implementation TermiosRunResult
- (instancetype)init {
    if (self = [super init]) {
        _standardOutput = @"";
        _standardError = @"";
    }
    return self;
}
@end

NSError *termios_run_error(TermiosRunError code, NSString *message) {
    return [NSError errorWithDomain:TermiosRunErrorDomain code:code userInfo:@{NSLocalizedDescriptionKey: message}];
}

NSString *termios_run_action_name(TermiosRunAction action) {
    switch (action) {
        case TermiosRunActionCommand: return @"run-command";
        case TermiosRunActionScript: return @"run-script";
        case TermiosRunActionTerminal: return @"open-terminal";
    }
    return @"unknown";
}

static BOOL has_nul(NSString *text) {
    return [text rangeOfString:@"\0"].location != NSNotFound;
}

static BOOL has_line_break(NSString *text) {
    return [text rangeOfCharacterFromSet:NSCharacterSet.newlineCharacterSet].location != NSNotFound;
}

static NSUInteger utf8_length(NSString *text) {
    return [text lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
}

// An absolute guest path on one line, without NUL bytes, that has a UTF-8
// form (a lone surrogate from JSON has none: its length is then 0).
static BOOL usable_guest_path(NSString *path) {
    NSUInteger length = utf8_length(path);
    return [path hasPrefix:@"/"] && !has_nul(path) && !has_line_break(path) && length > 0 && length < 4096;
}

static BOOL fail(NSError **error, NSString *message) {
    if (error != NULL)
        *error = termios_run_error(TermiosRunErrorInvalid, message);
    return NO;
}

BOOL termios_run_check(TermiosRunRequest *request, double *timeout, NSError **error) {
    if (request.action == TermiosRunActionScript) {
        NSString *path = request.scriptPath;
        if (path.length == 0 || !usable_guest_path(path))
            return fail(error, @"The script must be given as an absolute Linux path, such as /root/bin/backup.sh.");
        if (request.arguments.count > TERMIOS_RUN_ARGUMENTS_LIMIT)
            return fail(error, [NSString stringWithFormat:@"At most %d arguments can be passed.", TERMIOS_RUN_ARGUMENTS_LIMIT]);
        NSUInteger total = 0;
        for (NSString *argument in request.arguments) {
            if (has_nul(argument))
                return fail(error, @"An argument contains a NUL character.");
            total += utf8_length(argument) + 1;
        }
        if (total > TERMIOS_RUN_COMMAND_LIMIT)
            return fail(error, @"The arguments are longer than 64 KiB.");
    } else {
        NSString *command = request.command;
        if ([command stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet].length == 0)
            return fail(error, @"The command is empty.");
        if (has_nul(command))
            return fail(error, @"The command contains a NUL character.");
        if (utf8_length(command) > TERMIOS_RUN_COMMAND_LIMIT)
            return fail(error, @"The command is longer than 64 KiB; put it in a script file and use Run Script File.");
    }
    if (request.workingDirectory.length > 0 && !usable_guest_path(request.workingDirectory))
        return fail(error, @"The working directory must be an absolute Linux path, such as /root/src.");
    NSError *large = termios_run_input_size_error((long long) request.standardInput.length);
    if (large != nil) {
        if (error != NULL)
            *error = large;
        return NO;
    }
    double seconds = request.timeout;
    if (request.action == TermiosRunActionTerminal) {
        seconds = 0; // a visible session has no time limit
    } else if (seconds == 0) {
        seconds = TERMIOS_RUN_DEFAULT_TIMEOUT;
    } else if (!(seconds >= 1)) {
        return fail(error, @"The timeout must be at least 1 second.");
    } else if (seconds > TERMIOS_RUN_MAX_TIMEOUT) {
        return fail(error, [NSString stringWithFormat:@"The timeout can be at most %d seconds, because iOS ends "
                "Termios when an action runs in the background for longer than 30 seconds. Use Open Terminal with "
                "Command for longer work.", TERMIOS_RUN_MAX_TIMEOUT]);
    }
    if (timeout != NULL)
        *timeout = seconds;
    return YES;
}

NSUInteger termios_run_input_limit(void) {
    return TERMIOS_RUN_INPUT_LIMIT;
}

NSError *termios_run_input_size_error(long long bytes) {
    if (bytes <= (long long) TERMIOS_RUN_INPUT_LIMIT)
        return nil;
    return termios_run_error(TermiosRunErrorInvalid, @"The input is larger than 16 MiB.");
}

static NSArray<NSString *> *command_argv(TermiosRunRequest *request) {
    if (request.action == TermiosRunActionScript) {
        NSMutableArray<NSString *> *argv = [@[@"/bin/sh", @"-c", kScriptLauncher, request.scriptPath ?: @""] mutableCopy];
        [argv addObjectsFromArray:request.arguments ?: @[]];
        return argv;
    }
    return @[@"/bin/sh", @"-c", request.command ?: @""];
}

NSArray<NSString *> *termios_run_argv(TermiosRunRequest *request) {
    NSArray<NSString *> *command = command_argv(request);
    if (request.workingDirectory.length == 0)
        return command;
    return [@[@"/bin/sh", @"-c", kDirectoryLauncher, @"sh", request.workingDirectory] arrayByAddingObjectsFromArray:command];
}

NSArray<NSString *> *termios_run_environment(TermiosRunRequest *request, NSString *home, NSString *user,
        NSString *zone) {
    NSCharacterSet *unsafe = [NSCharacterSet characterSetWithCharactersInString:@" =\n\r\t"];
    if (!usable_guest_path(home))
        home = @"/";
    if (user.length == 0 || has_nul(user) || [user rangeOfCharacterFromSet:unsafe].location != NSNotFound)
        user = @"root";
    NSMutableArray<NSString *> *environment = [@[
        @"PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
        [@"HOME=" stringByAppendingString:home],
        [@"USER=" stringByAppendingString:user],
        [@"LOGNAME=" stringByAppendingString:user],
        @"SHELL=/bin/sh",
        @"LANG=C.UTF-8",
        @"TERM=dumb",
        [@"TERMIOS_SHORTCUT_ACTION=" stringByAppendingString:termios_run_action_name(request.action)],
    ] mutableCopy];
    if (zone.length > 0 && !has_nul(zone) && [zone rangeOfCharacterFromSet:unsafe].location == NSNotFound)
        [environment addObject:[@"TZ=" stringByAppendingString:zone]];
    return environment;
}

NSData *termios_run_pack(NSArray<NSString *> *strings) {
    NSMutableData *packed = [NSMutableData data];
    for (NSString *string in strings) {
        const char *bytes = string.UTF8String ?: "";
        [packed appendBytes:bytes length:strlen(bytes) + 1];
    }
    [packed appendBytes:"" length:1];
    return packed;
}

double termios_run_wait_seconds(double timeout, double elapsed) {
    double limit = TERMIOS_RUN_TIME_LIMIT - TERMIOS_RUN_STOP_RESERVE;
    if (!(timeout < limit))
        timeout = limit;
    if (!(elapsed >= 0))
        elapsed = 0;
    double left = timeout - elapsed;
    return left > 0 ? left : 0;
}

NSInteger termios_run_exit_status(int wait_status) {
    int signal = wait_status & 0x7f;
    if (signal != 0)
        return 128 + signal;
    return (wait_status >> 8) & 0xff;
}

// The length of the valid UTF-8 sequence at bytes[0], or 0.
static size_t utf8_sequence(const unsigned char *bytes, size_t length) {
    unsigned char c = bytes[0];
    size_t need;
    unsigned char low = 0x80, high = 0xbf;
    if (c < 0x80)
        return 1;
    else if (c >= 0xc2 && c <= 0xdf)
        need = 2;
    else if (c >= 0xe0 && c <= 0xef) {
        need = 3;
        if (c == 0xe0)
            low = 0xa0;
        else if (c == 0xed)
            high = 0x9f; // no surrogates
    } else if (c >= 0xf0 && c <= 0xf4) {
        need = 4;
        if (c == 0xf0)
            low = 0x90;
        else if (c == 0xf4)
            high = 0x8f;
    } else {
        return 0;
    }
    if (length < need)
        return 0;
    if (bytes[1] < low || bytes[1] > high)
        return 0;
    for (size_t i = 2; i < need; i++) {
        if (bytes[i] < 0x80 || bytes[i] > 0xbf)
            return 0;
    }
    return need;
}

NSString *termios_run_text(NSData *data) {
    NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
    if (text != nil)
        return text;
    NSMutableData *clean = [NSMutableData dataWithCapacity:data.length + 16];
    const unsigned char *bytes = data.bytes;
    size_t length = data.length;
    static const unsigned char replacement[] = {0xef, 0xbf, 0xbd};
    for (size_t i = 0; i < length;) {
        size_t n = utf8_sequence(bytes + i, length - i);
        if (n == 0) {
            [clean appendBytes:replacement length:sizeof(replacement)];
            i++;
        } else {
            [clean appendBytes:bytes + i length:n];
            i += n;
        }
    }
    return [[NSString alloc] initWithData:clean encoding:NSUTF8StringEncoding] ?: @"";
}

NSError *termios_run_denied_error(BOOL safe_mode) {
    if (safe_mode)
        return termios_run_error(TermiosRunErrorNotAllowed, @"Termios is in safe mode, so Shortcuts cannot run "
                "commands. Safe mode is turned off in Termios: Settings > Permissions.");
    return termios_run_error(TermiosRunErrorNotAllowed, @"Termios does not allow Shortcuts to run commands. Turn on "
            "\"Allow Shortcuts to run commands\" in Termios: Settings > Permissions.");
}

NSError *termios_run_locked_error(void) {
    return termios_run_error(TermiosRunErrorNotAllowed, @"The phone is locked. Unlock it and run the shortcut "
            "again, or turn on \"Allow Shortcuts to run commands while the phone is locked\" in Termios: "
            "Settings > Permissions.");
}

static NSString *tail(NSString *text, NSUInteger limit) {
    if (text.length <= limit)
        return text;
    NSRange range = [text rangeOfComposedCharacterSequencesForRange:NSMakeRange(text.length - limit, limit)];
    return [@"…" stringByAppendingString:[text substringWithRange:range]];
}

NSError *termios_run_timeout_error(double seconds, NSString *output, NSString *errors) {
    NSMutableString *message = [NSMutableString stringWithFormat:@"The command did not finish within %g seconds "
            "and was stopped. Use Open Terminal with Command for commands that take longer.", seconds];
    if (output.length > 0)
        [message appendFormat:@"\n\nStandard output before it was stopped:\n%@", tail(output, TERMIOS_RUN_TIMEOUT_TAIL)];
    if (errors.length > 0)
        [message appendFormat:@"\n\nStandard error before it was stopped:\n%@", tail(errors, TERMIOS_RUN_TIMEOUT_TAIL)];
    return termios_run_error(TermiosRunErrorTimedOut, message);
}

NSString *termios_run_event(TermiosRunAction action, NSInteger status, BOOL timed_out, double seconds) {
    NSString *result = timed_out ? (status < 0 ? @"timeout, left running" : @"timeout, stopped") :
            [NSString stringWithFormat:@"exit %ld", (long) status];
    return [NSString stringWithFormat:@"%@ %@ after %.1f s", termios_run_action_name(action), result, seconds];
}

// --- Queue Job ---

@implementation TermiosJobRequest
@end

@implementation TermiosJobQueued
- (instancetype)init {
    if (self = [super init]) {
        _jobID = @"";
        _message = @"";
    }
    return self;
}
@end

static BOOL matches(NSString *text, NSString *pattern) {
    if (text == nil)
        return NO;
    NSRegularExpression *expression = [NSRegularExpression regularExpressionWithPattern:pattern options:0 error:nil];
    return [expression firstMatchInString:text options:NSMatchingAnchored range:NSMakeRange(0, text.length)].range.length ==
            text.length;
}

// The names and keys termios jobd accepts (NAME_RE and KEY_RE there).
static NSString *const kTemplatePattern = @"^[A-Za-z0-9][A-Za-z0-9_-]{0,39}$";
static NSString *const kKeyPattern = @"^[A-Za-z0-9][A-Za-z0-9._:@+=,-]{0,127}$";

BOOL termios_job_check(TermiosJobRequest *request, NSError **error) {
    NSString *name = request.templateName;
    if (name.length == 0)
        return fail(error, @"Give the name of a job template defined in Linux (termios job template list shows them).");
    if (!matches(name, kTemplatePattern))
        return fail(error, @"A template name has up to 40 letters, digits, - and _, and starts with a letter or digit.");
    if (request.idempotencyKey.length > 0 && !matches(request.idempotencyKey, kKeyPattern))
        return fail(error, @"The idempotency key has up to 128 letters, digits and . _ : @ + = , -, and starts with "
                "a letter or digit.");
    if (request.input != nil) {
        if (has_nul(request.input))
            return fail(error, @"The input contains a NUL character.");
        if (utf8_length(request.input) > TERMIOS_JOB_INPUT_LIMIT)
            return fail(error, @"The input is longer than 60 KiB.");
    }
    if (request.notify < TermiosJobNotifyNever || request.notify > TermiosJobNotifyAlways)
        return fail(error, @"Notify is never, on failure or always.");
    return YES;
}

static NSString *utc(NSDate *date, NSString *format) {
    NSDateFormatter *formatter = [NSDateFormatter new];
    formatter.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
    formatter.timeZone = [NSTimeZone timeZoneForSecondsFromGMT:0];
    formatter.calendar = [NSCalendar calendarWithIdentifier:NSCalendarIdentifierGregorian];
    formatter.dateFormat = format;
    return [formatter stringFromDate:date];
}

NSString *termios_job_id(NSDate *date, uint32_t random) {
    return [NSString stringWithFormat:@"app-%@-%08x", utc(date, @"yyyyMMdd'T'HHmmss'Z'"), random];
}

NSString *termios_job_notify_name(TermiosJobNotify notify) {
    switch (notify) {
        case TermiosJobNotifyNever: return @"never";
        case TermiosJobNotifyFailure: return @"failure";
        case TermiosJobNotifyAlways: return @"always";
    }
    return @"never";
}

// Control and bidirectional formatting characters are refused by the daemon
// in origin; they become "?", and the text is cut to 200 bytes.
static NSString *clean_origin(NSString *origin) {
    if (origin.length == 0)
        return @"intent:Queue Job";
    NSMutableString *clean = [NSMutableString string];
    [origin enumerateSubstringsInRange:NSMakeRange(0, origin.length) options:NSStringEnumerationByComposedCharacterSequences
            usingBlock:^(NSString *piece, NSRange range, NSRange enclosing, BOOL *stop) {
        unichar c = [piece characterAtIndex:0];
        BOOL unsafe = c < 0x20 || (c >= 0x7f && c <= 0x9f) || c == 0x200e || c == 0x200f ||
                (c >= 0x202a && c <= 0x202e) || (c >= 0x2066 && c <= 0x2069);
        NSString *next = unsafe ? @"?" : piece;
        if (utf8_length(clean) + utf8_length(next) > 200) {
            *stop = YES;
            return;
        }
        [clean appendString:next];
    }];
    return clean;
}

NSData *termios_job_content(TermiosJobRequest *request, NSString *jobID, NSDate *date) {
    NSMutableDictionary *job = [@{
        @"format": @"termios-job/1",
        @"id": jobID,
        @"source": @"app",
        @"template": request.templateName ?: @"",
        @"origin": clean_origin(request.origin),
        @"notify": termios_job_notify_name(request.notify),
        @"created": utc(date, @"yyyy-MM-dd'T'HH:mm:ss'Z'"),
    } mutableCopy];
    if (request.input.length > 0)
        job[@"input"] = request.input;
    if (request.idempotencyKey.length > 0)
        job[@"idempotency_key"] = request.idempotencyKey;
    NSData *data = [NSJSONSerialization dataWithJSONObject:job options:NSJSONWritingSortedKeys error:nil];
    if (data == nil || data.length > TERMIOS_JOB_FILE_LIMIT)
        return nil;
    return data;
}

NSDictionary *termios_job_pointer(NSData *data) {
    if (data.length == 0 || data.length > TERMIOS_JOB_FILE_LIMIT)
        return nil;
    id object = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    if (![object isKindOfClass:NSDictionary.class])
        return nil;
    NSDictionary *record = object;
    id format = record[@"format"], pid = record[@"pid"], uid = record[@"uid"];
    id spool = record[@"spool"], wake = record[@"wake"];
    if (![format isEqual:@"termios-jobd-status/1"] || ![pid isKindOfClass:NSNumber.class] ||
            ![uid isKindOfClass:NSNumber.class] || ![spool isKindOfClass:NSString.class] ||
            ![wake isKindOfClass:NSString.class])
        return nil;
    if (CFGetTypeID((__bridge CFTypeRef) pid) == CFBooleanGetTypeID() ||
            CFGetTypeID((__bridge CFTypeRef) uid) == CFBooleanGetTypeID())
        return nil;
    long long pid_value = [pid longLongValue], uid_value = [uid longLongValue];
    if (pid_value <= 1 || pid_value > INT32_MAX || uid_value < 0 || uid_value > INT32_MAX ||
            [pid doubleValue] != (double) pid_value || [uid doubleValue] != (double) uid_value)
        return nil;
    if (!usable_guest_path(spool) || !usable_guest_path(wake) || [spool isEqualToString:@"/"])
        return nil;
    return @{@"pid": @(pid_value), @"uid": @(uid_value), @"spool": spool, @"wake": wake};
}

BOOL termios_jobd_cmdline(NSData *cmdline) {
    static const char needle[] = "termios-jobd";
    return cmdline.length > 0 && memmem(cmdline.bytes, cmdline.length, needle, sizeof(needle) - 1) != NULL;
}

NSString *termios_job_queued_message(NSString *jobID, BOOL daemon_running) {
    if (daemon_running)
        return [NSString stringWithFormat:@"Queued as %@.", jobID];
    return [NSString stringWithFormat:@"Queued as %@. termios jobd is not running, so the job waits until it starts "
            "(termios service start jobd, or termios service enable jobd to start it with Linux).", jobID];
}

NSError *termios_job_denied_error(BOOL safe_mode) {
    if (safe_mode)
        return termios_run_error(TermiosRunErrorNotAllowed, @"Termios is in safe mode, so Shortcuts cannot queue "
                "jobs. Safe mode is turned off in Termios: Settings > Permissions.");
    return termios_run_error(TermiosRunErrorNotAllowed, @"Termios does not allow Shortcuts to queue jobs. Turn on "
            "\"Allow Shortcuts to queue jobs\" in Termios: Settings > Permissions.");
}

// --- Output ---

#define COLLECTOR_CHUNK 16384
#define COLLECTOR_POLL_MS 100

@implementation TermiosOutputCollector {
    int _fd;
    NSUInteger _limit;
    NSMutableData *_data;
    BOOL _truncated;
    atomic_bool _stop;
    dispatch_semaphore_t _finished;
    BOOL _started, _joined;
}

- (instancetype)initWithFileDescriptor:(int)fd limit:(NSUInteger)limit {
    if (self = [super init]) {
        _fd = fd;
        _limit = limit;
        _data = [NSMutableData data];
        atomic_init(&_stop, false);
        _finished = dispatch_semaphore_create(0);
    }
    return self;
}

- (void)start {
    if (_started)
        return;
    _started = YES;
    NSThread *thread = [[NSThread alloc] initWithBlock:^{
        [self readUntilDone];
    }];
    thread.name = @"Shortcuts output";
    [thread start];
}

- (void)readUntilDone {
    char *buffer = malloc(COLLECTOR_CHUNK);
    while (buffer != NULL && !atomic_load(&_stop)) {
        struct pollfd poller = {.fd = _fd, .events = POLLIN};
        int ready = poll(&poller, 1, COLLECTOR_POLL_MS);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready < 0)
            break;
        if (ready == 0)
            continue;
        ssize_t n = read(_fd, buffer, COLLECTOR_CHUNK);
        if (n < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (n <= 0)
            break;
        @synchronized (self) {
            NSUInteger room = _data.length < _limit ? _limit - _data.length : 0;
            NSUInteger keep = (NSUInteger) n < room ? (NSUInteger) n : room;
            if (keep > 0)
                [_data appendBytes:buffer length:keep];
            if (keep < (NSUInteger) n)
                _truncated = YES;
        }
    }
    free(buffer);
    close(_fd);
    dispatch_semaphore_signal(_finished);
}

- (BOOL)waitForEndOfFile:(double)seconds {
    if (!_started || _joined)
        return YES;
    if (dispatch_semaphore_wait(_finished, dispatch_time(DISPATCH_TIME_NOW, (int64_t) (seconds * NSEC_PER_SEC))) != 0)
        return NO;
    _joined = YES;
    return YES;
}

- (void)stop {
    atomic_store(&_stop, true);
    if (!_started) {
        close(_fd);
        _started = _joined = YES;
        return;
    }
    if (!_joined) {
        dispatch_semaphore_wait(_finished, DISPATCH_TIME_FOREVER);
        _joined = YES;
    }
}

- (NSData *)data {
    @synchronized (self) {
        return [_data copy];
    }
}

- (BOOL)truncated {
    @synchronized (self) {
        return _truncated;
    }
}

@end
