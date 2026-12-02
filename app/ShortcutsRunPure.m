// The parts of the Shortcuts actions that need neither the guest nor UIKit:
// checking requests, building argv and the environment, exit statuses, text
// and output collection. Tested by tests/guest-commands/unit.m.

#import "ShortcutsRun.h"
#include <errno.h>
#include <poll.h>
#include <stdatomic.h>
#include <unistd.h>

NSErrorDomain const TermiosRunErrorDomain = @"dev.termios.shortcuts";

// Run Script File runs the file itself when it is executable, so its #! line
// counts, and with sh otherwise. The path and arguments are positional
// parameters of this fixed text, never part of it.
static NSString *const kScriptLauncher =
        @"if [ -x \"$0\" ] && [ ! -d \"$0\" ]; then exec \"$0\" \"$@\"; fi; exec /bin/sh \"$0\" \"$@\"";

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

// An absolute guest path on one line, without NUL bytes.
static BOOL usable_guest_path(NSString *path) {
    return [path hasPrefix:@"/"] && !has_nul(path) && !has_line_break(path) && utf8_length(path) < 4096;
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

NSArray<NSString *> *termios_run_argv(TermiosRunRequest *request) {
    if (request.action == TermiosRunActionScript) {
        NSMutableArray<NSString *> *argv = [@[@"/bin/sh", @"-c", kScriptLauncher, request.scriptPath ?: @""] mutableCopy];
        [argv addObjectsFromArray:request.arguments ?: @[]];
        return argv;
    }
    return @[@"/bin/sh", @"-c", request.command ?: @""];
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
