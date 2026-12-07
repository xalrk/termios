// Guest commands for audio: recording from the microphone, speech recognition
// of the microphone or an audio file, the list of speech voices, and playing
// audio files. They need Termios in the foreground.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <AVFoundation/AVFoundation.h>
#import <Speech/Speech.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#import "GuestCommandsSupport.h"
#import "KeepAlive.h"
#import "GuestPolicy.h"

#define AUDIO_DEFAULT_SECONDS 10
#define AUDIO_MAX_SECONDS 600
#define LISTEN_MAX_SECONDS 60
// Partial results that wait for a slow reader of termios listen --partial.
#define LISTEN_PARTIALS_MAX 8
#define AUDIO_FILE_LIMIT ((size_t) 256 << 20)

// Asks for microphone access once and waits for the answer.
static bool microphone_allowed(void) {
    dispatch_semaphore_t answered = dispatch_semaphore_create(0);
    __block BOOL granted = NO;
    void (^reply)(BOOL) = ^(BOOL ok) {
        granted = ok;
        dispatch_semaphore_signal(answered);
    };
    if (@available(iOS 17.0, *))
        [AVAudioApplication requestRecordPermissionWithCompletionHandler:reply];
    else
        [AVAudioSession.sharedInstance requestRecordPermission:reply];
    return guest_wait(answered, 120) && granted;
}

// The audio session is shared with the keep-alive through its helpers, which
// run on the main thread; these are called on guest threads. A use that
// begins only after the guest thread stopped waiting is ended at once, so
// begins and ends stay balanced.
static bool activate_recording(NSString **error) {
    NSMutableDictionary *state = [NSMutableDictionary dictionary];
    bool returned = guest_on_main(10, ^{
        NSString *failure = nil;
        bool ok = keepalive_audio_session_begin_use(KeepAliveAudioUseRecording, &failure);
        @synchronized (state) {
            if (state[@"abandoned"] != nil) {
                if (ok)
                    keepalive_audio_session_end_use();
                return;
            }
            state[@"ok"] = @(ok);
            if (failure != nil)
                state[@"failure"] = failure;
        }
    });
    @synchronized (state) {
        if (!returned && state[@"ok"] == nil) {
            state[@"abandoned"] = @YES;
            *error = @"the audio session did not respond";
            return false;
        }
        if ([state[@"ok"] boolValue])
            return true;
        *error = state[@"failure"] ?: @"audio session refused";
        return false;
    }
}

static void deactivate_recording(void) {
    guest_on_main(10, ^{
        keepalive_audio_session_end_use();
    });
}

static bool parse_duration(const char *text, double limit, double *seconds) {
    return guest_parse_timeout(text, seconds) && *seconds <= limit;
}

// While the microphone is open, a native alert says so and offers Stop.
// Returns 0 when ended() turned true or Stop was tapped (then *stopped is
// set), or the status of guest_run_ui (3, 4, 6 or a cancellation).
static int show_recording(double seconds, int stderr_fd, const char *name, NSString *message,
        bool (^ended)(void), bool *stopped) {
    // Main-thread state.
    __block UIAlertController *shown = nil;
    __block void (^close)(int) = nil;
    __block BOOL end_requested = NO, tapped = NO;
    __block bool closing = false; // guest thread only
    int status = guest_run_ui(seconds + 10, stderr_fd, name,
            ^UIViewController *(UIViewController *presenter, void (^finish)(int)) {
        if (end_requested) {
            finish(0);
            return nil;
        }
        UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"A Linux program is recording"
                message:message preferredStyle:UIAlertControllerStyleAlert];
        [alert addAction:[UIAlertAction actionWithTitle:@"Stop" style:UIAlertActionStyleDestructive
                handler:^(UIAlertAction *action) {
            tapped = YES;
            finish(0);
        }]];
        shown = alert;
        close = finish;
        [presenter presentViewController:alert animated:YES completion:nil];
        return alert;
    }, ^{
        if (closing || !ended())
            return;
        closing = true;
        dispatch_async(dispatch_get_main_queue(), ^{
            end_requested = YES;
            UIAlertController *alert = shown;
            void (^finish)(int) = close;
            if (finish == nil)
                return;
            UIViewController *presenting = alert.presentingViewController;
            if (presenting == nil)
                finish(0);
            else
                [presenting dismissViewControllerAnimated:YES completion:^{ finish(0); }];
        });
    });
    *stopped = tapped;
    return status;
}

static double audio_file_seconds(NSURL *url) {
    AVAudioFile *file = [[AVAudioFile alloc] initForReading:url error:nil];
    double rate = file.fileFormat.sampleRate;
    return file != nil && rate > 0 ? (double) file.length / rate : 0;
}

// --- termios record ---

@interface TermiosRecorderDelegate : NSObject <AVAudioRecorderDelegate>
@property dispatch_semaphore_t done;
@property BOOL ok;
@property (atomic) BOOL ended;
@end

@implementation TermiosRecorderDelegate

- (void)audioRecorderDidFinishRecording:(AVAudioRecorder *)recorder successfully:(BOOL)flag {
    self.ok = flag;
    self.ended = YES;
    dispatch_semaphore_signal(self.done);
}

- (void)audioRecorderEncodeErrorDidOccur:(AVAudioRecorder *)recorder error:(NSError *)error {
    self.ok = NO;
    self.ended = YES;
    dispatch_semaphore_signal(self.done);
}

@end

int guest_record_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s [-d SECONDS] FILE.m4a|FILE.wav\nRecords from the microphone (default %d s, "
                "at most %d) while an alert with Stop is shown.\n", name, AUDIO_DEFAULT_SECONDS, AUDIO_MAX_SECONDS);
        return 0;
    }
    __block double seconds = AUDIO_DEFAULT_SECONDS;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "d:", ^bool(char option, const char *value) {
        return parse_duration(value, AUDIO_MAX_SECONDS, &seconds);
    }, positional);
    NSString *path = count == 1 ? guest_string(positional[0]) : nil;
    NSString *extension = path.pathExtension.lowercaseString;
    if (count != 1 || !([extension isEqualToString:@"m4a"] || [extension isEqualToString:@"wav"])) {
        dprintf(stderr_fd, "usage: %s [-d SECONDS] FILE.m4a|FILE.wav\n", name);
        return GUEST_EXIT_USAGE;
    }
    NSString *parent = path.stringByDeletingLastPathComponent;
    if (!guest_is_directory(parent.length > 0 ? parent.UTF8String : ".")) {
        dprintf(stderr_fd, "%s: %s: no such directory for the recording\n", name, positional[0]);
        return GUEST_EXIT_USAGE;
    }
    if (!guest_foreground(3)) {
        dprintf(stderr_fd, "%s: Termios is not in the foreground\n", name);
        return GUEST_EXIT_BACKGROUND;
    }
    if (!microphone_allowed()) {
        dprintf(stderr_fd, "%s: microphone access is not allowed; enable it in Settings\n", name);
        return 1;
    }
    if (!guest_audio_claim(true)) {
        dprintf(stderr_fd, "%s: audio is in use by another command; try again when it ends\n", name);
        return GUEST_EXIT_BUSY;
    }
    NSString *error = nil;
    if (!activate_recording(&error)) {
        guest_audio_release();
        dprintf(stderr_fd, "%s: cannot start audio: %s\n", name, error.UTF8String);
        return 1;
    }
    NSURL *temporary = [NSURL fileURLWithPath:[NSTemporaryDirectory() stringByAppendingPathComponent:
            [NSString stringWithFormat:@"termios-%@.%@", NSUUID.UUID.UUIDString, extension]]];
    NSDictionary *settings = [extension isEqualToString:@"wav"] ?
            @{AVFormatIDKey: @(kAudioFormatLinearPCM), AVSampleRateKey: @44100, AVNumberOfChannelsKey: @1,
              AVLinearPCMBitDepthKey: @16, AVLinearPCMIsFloatKey: @NO, AVLinearPCMIsBigEndianKey: @NO} :
            @{AVFormatIDKey: @(kAudioFormatMPEG4AAC), AVSampleRateKey: @44100, AVNumberOfChannelsKey: @1,
              AVEncoderAudioQualityKey: @(AVAudioQualityHigh)};
    NSError *failure = nil;
    AVAudioRecorder *recorder = [[AVAudioRecorder alloc] initWithURL:temporary settings:settings error:&failure];
    TermiosRecorderDelegate *delegate = [TermiosRecorderDelegate new];
    delegate.done = dispatch_semaphore_create(0);
    recorder.delegate = delegate;
    if (recorder == nil || ![recorder recordForDuration:seconds]) {
        deactivate_recording();
        guest_audio_release();
        dprintf(stderr_fd, "%s: cannot record: %s\n", name, failure.localizedDescription.UTF8String ?: "unknown error");
        return 1;
    }
    bool stopped = false;
    int status = show_recording(seconds, stderr_fd, name,
            [NSString stringWithFormat:@"Audio from the microphone, for up to %g s. Stop ends the recording.", seconds],
            ^bool { return delegate.ended; }, &stopped);
    // A call, Siri or a move to the background stops the recorder without a
    // delegate call, so the end is not waited for indefinitely.
    if (!delegate.ended)
        [recorder stop];
    guest_wait(delegate.done, 2);
    deactivate_recording();
    guest_audio_release();
    if (guest_cancelled() || status != 0) {
        [NSFileManager.defaultManager removeItemAtURL:temporary error:nil];
        return guest_cancelled() ? 1 : status;
    }
    double recorded = audio_file_seconds(temporary);
    bool ok = guest_copy_into_guest(temporary, positional[0], &error);
    NSNumber *size = [[NSFileManager.defaultManager attributesOfItemAtPath:temporary.path error:nil]
            objectForKey:NSFileSize];
    [NSFileManager.defaultManager removeItemAtURL:temporary error:nil];
    if (!ok) {
        dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
        return 1;
    }
    bool interrupted = !stopped && recorded + 0.5 < seconds;
    guest_print_json(stdout_fd, @{@"file": path, @"seconds": @(recorded), @"requested_seconds": @(seconds),
            @"stopped": @(stopped), @"interrupted": @(interrupted), @"bytes": size ?: @0});
    return 0;
}

// --- termios listen ---

int guest_listen_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s [-d SECONDS] [-l LANGUAGE] [-o | -n] [--partial] [AUDIO-FILE]\n"
                "Transcribes speech from the microphone (default %d s) or an audio file.\n"
                "Recognition runs on the device when the language supports it; -o requires\n"
                "that, and -n allows sending the audio to Apple's servers. --partial prints\n"
                "each partial transcription as a JSON line {\"partial\":true,\"text\":...}\n"
                "while the speech goes on, before the final object.\n", name, AUDIO_DEFAULT_SECONDS);
        return 0;
    }
    static const struct guest_long_option long_options[] = {{"partial", "-p", false}, {NULL, NULL, false}};
    char *mapped[2 * argc + 1];
    argc = guest_map_long_options(argc, argv, "d:l:", long_options, mapped);
    __block double seconds = AUDIO_DEFAULT_SECONDS;
    __block NSString *language = nil;
    __block bool require_device = false, allow_network = false, partial = false;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, mapped, "d:l:onp", ^bool(char option, const char *value) {
        switch (option) {
            case 'd': return parse_duration(value, LISTEN_MAX_SECONDS, &seconds);
            case 'l': language = guest_string(value); return true;
            case 'o': require_device = true; return true;
            case 'n': allow_network = true; return true;
            case 'p': partial = true; return true;
        }
        return false;
    }, positional);
    if (count < 0 || count > 1 || (require_device && allow_network)) {
        dprintf(stderr_fd, "usage: %s [-d SECONDS] [-l LANGUAGE] [-o | -n] [--partial] [AUDIO-FILE]\n", name);
        return GUEST_EXIT_USAGE;
    }
    bool from_file = count == 1;
    // The dispatcher asked for speech; the microphone needs record as well.
    int denied = from_file ? 0 : guest_policy_check(stderr_fd, name, GUEST_CAP_RECORD, "", "microphone for listen");
    if (denied)
        return denied;
    SFSpeechRecognizer *recognizer = language != nil ?
            [[SFSpeechRecognizer alloc] initWithLocale:[NSLocale localeWithLocaleIdentifier:language]] :
            [SFSpeechRecognizer new];
    if (recognizer == nil) {
        dprintf(stderr_fd, "%s: no speech recognition for this language\n", name);
        return GUEST_EXIT_USAGE;
    }
    bool on_device = recognizer.supportsOnDeviceRecognition && !allow_network;
    if (!on_device && !allow_network) {
        dprintf(stderr_fd, "%s: recognition on the device is not available for this language; "
                "-n allows Apple's servers\n", name);
        return 1;
    }
    if (!guest_foreground(3)) {
        dprintf(stderr_fd, "%s: Termios is not in the foreground\n", name);
        return GUEST_EXIT_BACKGROUND;
    }
    dispatch_semaphore_t authorized = dispatch_semaphore_create(0);
    __block SFSpeechRecognizerAuthorizationStatus status = SFSpeechRecognizerAuthorizationStatusNotDetermined;
    [SFSpeechRecognizer requestAuthorization:^(SFSpeechRecognizerAuthorizationStatus answer) {
        status = answer;
        dispatch_semaphore_signal(authorized);
    }];
    if (!guest_wait(authorized, 120) || status != SFSpeechRecognizerAuthorizationStatusAuthorized) {
        dprintf(stderr_fd, "%s: speech recognition is not allowed; enable it in Settings\n", name);
        return 1;
    }
    NSURL *temporary = nil;
    SFSpeechRecognitionRequest *request;
    AVAudioEngine *engine = nil;
    if (from_file) {
        NSString *error = nil;
        temporary = guest_copy_to_temporary(positional[0], &error);
        if (temporary == nil) {
            dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
            return GUEST_EXIT_USAGE;
        }
        NSNumber *size = [[NSFileManager.defaultManager attributesOfItemAtPath:temporary.path error:nil]
                objectForKey:NSFileSize];
        if (size.unsignedLongLongValue > AUDIO_FILE_LIMIT) {
            guest_remove_temporary(temporary);
            dprintf(stderr_fd, "%s: the audio file is larger than 256 MiB\n", name);
            return GUEST_EXIT_USAGE;
        }
        request = [[SFSpeechURLRecognitionRequest alloc] initWithURL:temporary];
    } else {
        if (!microphone_allowed()) {
            dprintf(stderr_fd, "%s: microphone access is not allowed; enable it in Settings\n", name);
            return 1;
        }
        if (!guest_audio_claim(true)) {
            dprintf(stderr_fd, "%s: audio is in use by another command; try again when it ends\n", name);
            return GUEST_EXIT_BUSY;
        }
        NSString *error = nil;
        if (!activate_recording(&error)) {
            guest_audio_release();
            dprintf(stderr_fd, "%s: cannot start audio: %s\n", name, error.UTF8String);
            return 1;
        }
        SFSpeechAudioBufferRecognitionRequest *buffers = [SFSpeechAudioBufferRecognitionRequest new];
        engine = [AVAudioEngine new];
        AVAudioInputNode *input = engine.inputNode;
        AVAudioFormat *format = [input outputFormatForBus:0];
        // Without an input route the format is empty, and installing a tap
        // with it raises an exception that would end the app.
        NSString *problem = nil;
        if (format.sampleRate <= 0 || format.channelCount == 0) {
            problem = @"no audio input is available";
        } else {
            @try {
                [input installTapOnBus:0 bufferSize:4096 format:format
                                 block:^(AVAudioPCMBuffer *buffer, AVAudioTime *when) {
                    [buffers appendAudioPCMBuffer:buffer];
                }];
                NSError *failure = nil;
                [engine prepare];
                if (![engine startAndReturnError:&failure]) {
                    [input removeTapOnBus:0];
                    problem = failure.localizedDescription ?: @"unknown error";
                }
            } @catch (NSException *exception) {
                problem = exception.reason ?: exception.name;
            }
        }
        if (problem != nil) {
            deactivate_recording();
            guest_audio_release();
            dprintf(stderr_fd, "%s: cannot start the microphone: %s\n", name, problem.UTF8String);
            return 1;
        }
        request = buffers;
    }
    request.shouldReportPartialResults = partial;
    request.requiresOnDeviceRecognition = on_device;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block SFSpeechRecognitionResult *final = nil;
    __block NSString *failure = nil;
    __block bool answered = false;
    // With --partial, the partial results not yet written. This thread
    // writes them only as far as the reader takes them without waiting, so a
    // reader that stops reading never holds up the end of listening; beyond
    // LISTEN_PARTIALS_MAX the oldest are dropped, as each partial result
    // supersedes the one before it.
    GuestPendingOutput *partials = [[GuestPendingOutput alloc] initWithLimit:LISTEN_PARTIALS_MAX];
    __block NSString *last_partial = nil;
    void (^print_partials)(void) = ^{
        [partials flushNow:stdout_fd];
    };
    SFSpeechRecognitionTask *task = [recognizer recognitionTaskWithRequest:request
            resultHandler:^(SFSpeechRecognitionResult *result, NSError *error) {
        if (partial && result != nil && !result.isFinal && error == nil) {
            NSString *text = result.bestTranscription.formattedString ?: @"";
            NSData *line = nil;
            @synchronized (partials) {
                // The same text again (a new timing, a changed confidence) is
                // not printed twice.
                if (![text isEqualToString:last_partial]) {
                    last_partial = text;
                    line = guest_json_line(@{@"partial": @YES, @"text": text});
                }
            }
            if (line != nil)
                [partials add:line];
        }
        if (result.isFinal || error != nil) {
            if (final == nil && failure == nil) {
                final = result;
                failure = result == nil ? error.localizedDescription : nil;
                answered = true;
                dispatch_semaphore_signal(done);
            }
        }
    }];
    bool finished = false;
    int ui_status = 0;
    if (engine != nil) {
        // Listen for the given time, or until Stop, then let the recogniser
        // finish.
        CFAbsoluteTime begin = CFAbsoluteTimeGetCurrent();
        bool stopped = false;
        ui_status = show_recording(seconds, stderr_fd, name,
                [NSString stringWithFormat:@"Speech from the microphone, for up to %g s%@. Stop ends listening.",
                        seconds, on_device ? @", recognised on this device" : @", sent to Apple for recognition"],
                ^bool {
                    print_partials();
                    return answered || CFAbsoluteTimeGetCurrent() - begin >= seconds;
                }, &stopped);
        finished = answered;
        [engine stop];
        [engine.inputNode removeTapOnBus:0];
        [(SFSpeechAudioBufferRecognitionRequest *) request endAudio];
        deactivate_recording();
        guest_audio_release();
        if (ui_status != 0 && !guest_cancelled()) {
            [task cancel];
            return ui_status;
        }
        CFAbsoluteTime ending = CFAbsoluteTimeGetCurrent();
        while (!finished && !guest_cancelled() && CFAbsoluteTimeGetCurrent() - ending < 15) {
            finished = guest_wait(done, 0.2);
            print_partials();
        }
    } else {
        CFAbsoluteTime reading = CFAbsoluteTimeGetCurrent();
        while (!finished && !guest_cancelled() && CFAbsoluteTimeGetCurrent() - reading < 120) {
            finished = guest_wait(done, 0.2);
            print_partials();
        }
    }
    // The microphone is off: what waits may now wait for the reader, until
    // the command is cancelled, before the final result.
    if (!guest_cancelled())
        [partials flushAll:stdout_fd cancelled:^bool { return guest_cancelled(); }];
    if (!finished)
        [task cancel];
    if (temporary != nil)
        guest_remove_temporary(temporary);
    if (guest_cancelled())
        return 1;
    if (!finished) {
        dprintf(stderr_fd, "%s: no result in time\n", name);
        return GUEST_EXIT_TIMEOUT;
    }
    if (final == nil) {
        dprintf(stderr_fd, "%s: %s\n", name, failure.UTF8String ?: "nothing was recognised");
        return 1;
    }
    NSMutableArray *segments = [NSMutableArray array];
    for (SFTranscriptionSegment *segment in final.bestTranscription.segments)
        [segments addObject:@{@"text": segment.substring, @"start": @(segment.timestamp),
                @"duration": @(segment.duration), @"confidence": @(segment.confidence)}];
    // A reader that stopped reading cannot hold the command after Ctrl-C.
    NSData *line = guest_json_line(@{@"text": final.bestTranscription.formattedString ?: @"", @"segments": segments,
            @"on_device": @(on_device), @"language": recognizer.locale.localeIdentifier ?: @""});
    guest_write_cancellable(stdout_fd, line.bytes, line.length, ^bool { return guest_cancelled(); });
    return 0;
}

// --- termios voices ---

int guest_voices_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s [-l LANGUAGE]\nLists the speech voices for termios say.\n", name);
        return 0;
    }
    __block NSString *language = nil;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "l:", ^bool(char option, const char *value) {
        language = guest_string(value);
        return true;
    }, positional);
    if (count != 0) {
        dprintf(stderr_fd, "usage: %s [-l LANGUAGE]\n", name);
        return GUEST_EXIT_USAGE;
    }
    NSMutableArray *voices = [NSMutableArray array];
    for (AVSpeechSynthesisVoice *voice in AVSpeechSynthesisVoice.speechVoices) {
        if (language != nil && ![voice.language.lowercaseString hasPrefix:language.lowercaseString])
            continue;
        [voices addObject:@{@"identifier": voice.identifier ?: @"", @"name": voice.name ?: @"",
                @"language": voice.language ?: @"",
                @"quality": voice.quality == AVSpeechSynthesisVoiceQualityEnhanced ? @"enhanced" : @"default"}];
    }
    guest_print_json(stdout_fd, @{@"voices": voices});
    return 0;
}

// --- termios media ---

// One player for the app, on the main thread. While it plays it holds an
// audio claim (as speech does) and a use of the shared session; it lets both
// go whenever it pauses, so a paused or stopped player never keeps the
// session active. Termios going to the background pauses it: the player
// never keeps the app running by itself.
@interface TermiosMediaPlayer : NSObject <AVAudioPlayerDelegate>
@property AVAudioPlayer *player;
@property NSURL *temporaryCopy;
@property NSString *file;
@property BOOL playing;
@property BOOL holding;
@property NSString *pausedBy;
@end

static TermiosMediaPlayer *media;

@implementation TermiosMediaPlayer

+ (TermiosMediaPlayer *)shared {
    if (media == nil) {
        media = [TermiosMediaPlayer new];
        NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
        [center addObserver:media selector:@selector(enteredBackground:)
                       name:UIApplicationDidEnterBackgroundNotification object:nil];
        [center addObserver:media selector:@selector(interrupted:) name:AVAudioSessionInterruptionNotification
                     object:nil];
    }
    return media;
}

- (NSString *)hold {
    if (self.holding)
        return nil;
    if (!guest_audio_claim(false))
        return @"the microphone is recording; try again when it stops";
    NSString *failure = nil;
    if (!keepalive_audio_session_begin_use(KeepAliveAudioUseSpeech, &failure)) {
        guest_audio_release();
        return [@"cannot start audio: " stringByAppendingString:failure ?: @"audio session refused"];
    }
    self.holding = YES;
    return nil;
}

- (void)letGo {
    if (!self.holding)
        return;
    self.holding = NO;
    keepalive_audio_session_end_use();
    guest_audio_release();
}

- (void)pauseBecause:(NSString *)reason {
    if (!self.playing)
        return;
    [self.player pause];
    self.playing = NO;
    self.pausedBy = reason;
    [self letGo];
}

- (void)clear {
    [self.player stop];
    self.player.delegate = nil;
    self.player = nil;
    self.playing = NO;
    self.pausedBy = nil;
    self.file = nil;
    [self letGo];
    if (self.temporaryCopy != nil)
        guest_remove_temporary(self.temporaryCopy);
    self.temporaryCopy = nil;
}

- (void)enteredBackground:(NSNotification *)notification {
    [self pauseBecause:@"background"];
}

- (void)interrupted:(NSNotification *)notification {
    NSNumber *type = notification.userInfo[AVAudioSessionInterruptionTypeKey];
    if (type.unsignedIntegerValue == AVAudioSessionInterruptionTypeBegan)
        [self pauseBecause:@"interruption"];
}

- (void)audioPlayerDidFinishPlaying:(AVAudioPlayer *)player successfully:(BOOL)flag {
    if (player == self.player)
        [self clear];
}

- (void)audioPlayerDecodeErrorDidOccur:(AVAudioPlayer *)player error:(NSError *)error {
    if (player == self.player)
        [self clear];
}

- (NSDictionary *)info {
    if (self.player == nil)
        return @{@"state": @"stopped"};
    return @{@"state": self.playing ? @"playing" : @"paused", @"file": self.file ?: @"",
            @"position": @(self.player.currentTime), @"duration": @(self.player.duration),
            @"paused_by": self.playing || self.pausedBy == nil ? [NSNull null] : self.pausedBy};
}

@end

#define MEDIA_USAGE "usage: %s play FILE | pause | resume | stop | info\n"

// Runs block on the main thread with the player; it returns an error message
// or nil. The guest thread waits for it. When the command gives up (timeout
// or a signal) before the block has started, the block never runs: abandoned
// runs in its place, on the main thread whenever it gets there. A block
// that has started is waited for, so its result is the command's.
static int media_on_main(int stderr_fd, const char *name, NSString *(^block)(TermiosMediaPlayer *player),
        void (^abandoned)(void)) {
    NSMutableDictionary *result = [NSMutableDictionary dictionary];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    if (!guest_on_main(10, ^{
        BOOL skip;
        @synchronized (result) {
            skip = result[@"abandoned"] != nil;
            result[@"started"] = @YES;
        }
        if (skip) {
            if (abandoned != nil)
                abandoned();
            return;
        }
        NSString *failure = block([TermiosMediaPlayer shared]);
        @synchronized (result) {
            result[@"done"] = @YES;
            if (failure != nil)
                result[@"failure"] = failure;
        }
        dispatch_semaphore_signal(done);
    })) {
        BOOL started;
        @synchronized (result) {
            started = result[@"started"] != nil;
            if (!started)
                result[@"abandoned"] = @YES;
        }
        if (!started) {
            if (guest_cancelled())
                return 1;
            dprintf(stderr_fd, "%s: the player did not respond\n", name);
            return GUEST_EXIT_TIMEOUT;
        }
        dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    }
    @synchronized (result) {
        NSString *failure = result[@"failure"];
        if (failure != nil) {
            dprintf(stderr_fd, "%s: %s\n", name, failure.UTF8String);
            return [failure hasPrefix:@"the microphone"] ? GUEST_EXIT_BUSY : 1;
        }
    }
    return 0;
}

int guest_media_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, MEDIA_USAGE
                "Plays an audio file from Linux (MP3, AAC, M4A, WAV, AIFF, CAF, FLAC) in Termios, one at a\n"
                "time: play replaces what is playing and returns at once. info prints the state, file,\n"
                "position and duration as JSON. Playback needs Termios in the foreground and pauses\n"
                "when Termios goes to the background; resume continues it.\n", name);
        return 0;
    }
    const char *action = argc >= 2 ? argv[1] : "";
    bool play = strcmp(action, "play") == 0;
    if ((play && argc != 3) || (!play && argc != 2) ||
            !(play || strcmp(action, "pause") == 0 || strcmp(action, "resume") == 0 || strcmp(action, "stop") == 0 ||
              strcmp(action, "info") == 0)) {
        dprintf(stderr_fd, MEDIA_USAGE, name);
        return GUEST_EXIT_USAGE;
    }
    @autoreleasepool {
        if (strcmp(action, "info") == 0) {
            __block NSDictionary *info = nil;
            int status = media_on_main(stderr_fd, name, ^NSString *(TermiosMediaPlayer *player) {
                info = [player info];
                return nil;
            }, nil);
            if (status == 0)
                guest_print_json(stdout_fd, info);
            return status;
        }
        if (strcmp(action, "pause") == 0) {
            return media_on_main(stderr_fd, name, ^NSString *(TermiosMediaPlayer *player) {
                if (!player.playing)
                    return @"nothing is playing";
                [player pauseBecause:@"command"];
                return nil;
            }, nil);
        }
        if (strcmp(action, "stop") == 0) {
            return media_on_main(stderr_fd, name, ^NSString *(TermiosMediaPlayer *player) {
                if (player.player == nil)
                    return @"nothing is playing";
                [player clear];
                return nil;
            }, nil);
        }
        // play and resume start sound, which needs the foreground.
        if (!guest_foreground(3)) {
            dprintf(stderr_fd, "%s: Termios is not in the foreground\n", name);
            return GUEST_EXIT_BACKGROUND;
        }
        if (!play) {
            return media_on_main(stderr_fd, name, ^NSString *(TermiosMediaPlayer *player) {
                if (player.player == nil || player.playing)
                    return player.playing ? @"already playing" : @"nothing is paused";
                if (UIApplication.sharedApplication.applicationState == UIApplicationStateBackground)
                    return @"Termios is not in the foreground";
                NSString *failure = [player hold];
                if (failure != nil)
                    return failure;
                if (![player.player play]) {
                    [player letGo];
                    return @"playback did not resume";
                }
                player.playing = YES;
                player.pausedBy = nil;
                return nil;
            }, nil);
        }
        NSString *error = nil;
        NSURL *copy = guest_copy_to_temporary(argv[2], &error);
        if (copy == nil) {
            dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
            return GUEST_EXIT_USAGE;
        }
        NSNumber *size = [[NSFileManager.defaultManager attributesOfItemAtPath:copy.path error:nil]
                objectForKey:NSFileSize];
        if (size.unsignedLongLongValue > AUDIO_FILE_LIMIT) {
            guest_remove_temporary(copy);
            dprintf(stderr_fd, "%s: the audio file is larger than 256 MiB\n", name);
            return GUEST_EXIT_USAGE;
        }
        NSError *failure = nil;
        AVAudioPlayer *player = [[AVAudioPlayer alloc] initWithContentsOfURL:copy error:&failure];
        if (player == nil || ![player prepareToPlay]) {
            guest_remove_temporary(copy);
            dprintf(stderr_fd, "%s: %s: not an audio file Termios can play\n", name, argv[2]);
            return GUEST_EXIT_USAGE;
        }
        NSString *file = guest_string(argv[2]);
        __block NSDictionary *started = nil;
        int status = media_on_main(stderr_fd, name, ^NSString *(TermiosMediaPlayer *shared) {
            [shared clear];
            if (UIApplication.sharedApplication.applicationState == UIApplicationStateBackground) {
                guest_remove_temporary(copy);
                return @"Termios is not in the foreground";
            }
            NSString *refusal = [shared hold];
            if (refusal != nil) {
                guest_remove_temporary(copy);
                return refusal;
            }
            shared.player = player;
            shared.temporaryCopy = copy;
            shared.file = file;
            player.delegate = shared;
            if (![player play]) {
                [shared clear];
                return @"playback did not start";
            }
            shared.playing = YES;
            started = [shared info];
            return nil;
        }, ^{
            guest_remove_temporary(copy);
        });
        if (status == 0 && started != nil)
            guest_print_json(stdout_fd, started);
        return status;
    }
}

#endif
