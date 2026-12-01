// Guest commands for audio: recording from the microphone, speech recognition
// of the microphone or an audio file, and the list of speech voices. They need
// TermiOS in the foreground: the app does not declare the audio background mode.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <AVFoundation/AVFoundation.h>
#import <Speech/Speech.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#import "GuestCommandsSupport.h"

#define AUDIO_DEFAULT_SECONDS 10
#define AUDIO_MAX_SECONDS 600
#define LISTEN_MAX_SECONDS 60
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

static bool activate_recording(NSString **error) {
    NSError *failure = nil;
    AVAudioSession *session = AVAudioSession.sharedInstance;
    if (![session setCategory:AVAudioSessionCategoryPlayAndRecord mode:AVAudioSessionModeDefault
                      options:AVAudioSessionCategoryOptionDefaultToSpeaker error:&failure] ||
            ![session setActive:YES error:&failure]) {
        *error = failure.localizedDescription ?: @"audio session refused";
        return false;
    }
    return true;
}

static void deactivate_recording(void) {
    [AVAudioSession.sharedInstance setActive:NO withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation
                                       error:nil];
}

static bool parse_duration(const char *text, double limit, double *seconds) {
    return guest_parse_timeout(text, seconds) && *seconds <= limit;
}

// --- termios record ---

@interface TermiosRecorderDelegate : NSObject <AVAudioRecorderDelegate>
@property dispatch_semaphore_t done;
@property BOOL ok;
@end

@implementation TermiosRecorderDelegate

- (void)audioRecorderDidFinishRecording:(AVAudioRecorder *)recorder successfully:(BOOL)flag {
    self.ok = flag;
    dispatch_semaphore_signal(self.done);
}

- (void)audioRecorderEncodeErrorDidOccur:(AVAudioRecorder *)recorder error:(NSError *)error {
    self.ok = NO;
    dispatch_semaphore_signal(self.done);
}

@end

int guest_record_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s [-d SECONDS] FILE.m4a|FILE.wav\nRecords from the microphone (default %d s, "
                "at most %d).\n", name, AUDIO_DEFAULT_SECONDS, AUDIO_MAX_SECONDS);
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
    // Permission check point: capability "microphone", target the output
    // file and duration, after parsing and before the microphone opens.
    if (!guest_foreground(3)) {
        dprintf(stderr_fd, "%s: TermiOS is not in the foreground\n", name);
        return GUEST_EXIT_BACKGROUND;
    }
    if (!microphone_allowed()) {
        dprintf(stderr_fd, "%s: microphone access is not allowed; enable it in Settings\n", name);
        return 1;
    }
    NSString *error = nil;
    if (!activate_recording(&error)) {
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
        dprintf(stderr_fd, "%s: cannot record: %s\n", name, failure.localizedDescription.UTF8String ?: "unknown error");
        return 1;
    }
    bool finished = guest_wait(delegate.done, seconds + 5);
    if (!finished)
        [recorder stop];
    deactivate_recording();
    if (guest_cancelled()) {
        [NSFileManager.defaultManager removeItemAtURL:temporary error:nil];
        return 1;
    }
    bool ok = guest_copy_into_guest(temporary, path.UTF8String, &error);
    NSNumber *size = [[NSFileManager.defaultManager attributesOfItemAtPath:temporary.path error:nil]
            objectForKey:NSFileSize];
    [NSFileManager.defaultManager removeItemAtURL:temporary error:nil];
    if (!ok) {
        dprintf(stderr_fd, "%s: %s\n", name, error.UTF8String);
        return 1;
    }
    guest_print_json(stdout_fd, @{@"file": path, @"seconds": @(seconds), @"bytes": size ?: @0});
    return 0;
}

// --- termios listen ---

int guest_listen_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s [-d SECONDS] [-l LANGUAGE] [-o] [AUDIO-FILE]\n"
                "Transcribes speech from the microphone (default %d s) or an audio file.\n"
                "-o requires recognition on the device, without sending audio to Apple.\n", name, AUDIO_DEFAULT_SECONDS);
        return 0;
    }
    __block double seconds = AUDIO_DEFAULT_SECONDS;
    __block NSString *language = nil;
    __block bool on_device = false;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "d:l:o", ^bool(char option, const char *value) {
        switch (option) {
            case 'd': return parse_duration(value, LISTEN_MAX_SECONDS, &seconds);
            case 'l': language = guest_string(value); return true;
            case 'o': on_device = true; return true;
        }
        return false;
    }, positional);
    if (count > 1) {
        dprintf(stderr_fd, "usage: %s [-d SECONDS] [-l LANGUAGE] [-o] [AUDIO-FILE]\n", name);
        return GUEST_EXIT_USAGE;
    }
    bool from_file = count == 1;
    // Permission check point: capability "speech" (and "microphone" without a
    // file), target the file or duration, after parsing and before any audio.
    SFSpeechRecognizer *recognizer = language != nil ?
            [[SFSpeechRecognizer alloc] initWithLocale:[NSLocale localeWithLocaleIdentifier:language]] :
            [SFSpeechRecognizer new];
    if (recognizer == nil) {
        dprintf(stderr_fd, "%s: no speech recognition for this language\n", name);
        return GUEST_EXIT_USAGE;
    }
    if (on_device && !recognizer.supportsOnDeviceRecognition) {
        dprintf(stderr_fd, "%s: recognition on the device is not available for this language\n", name);
        return 1;
    }
    if (!guest_foreground(3)) {
        dprintf(stderr_fd, "%s: TermiOS is not in the foreground\n", name);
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
        request = [[SFSpeechURLRecognitionRequest alloc] initWithURL:temporary];
    } else {
        if (!microphone_allowed()) {
            dprintf(stderr_fd, "%s: microphone access is not allowed; enable it in Settings\n", name);
            return 1;
        }
        NSString *error = nil;
        if (!activate_recording(&error)) {
            dprintf(stderr_fd, "%s: cannot start audio: %s\n", name, error.UTF8String);
            return 1;
        }
        SFSpeechAudioBufferRecognitionRequest *buffers = [SFSpeechAudioBufferRecognitionRequest new];
        engine = [AVAudioEngine new];
        AVAudioInputNode *input = engine.inputNode;
        [input installTapOnBus:0 bufferSize:4096 format:[input outputFormatForBus:0]
                         block:^(AVAudioPCMBuffer *buffer, AVAudioTime *when) {
            [buffers appendAudioPCMBuffer:buffer];
        }];
        NSError *failure = nil;
        [engine prepare];
        if (![engine startAndReturnError:&failure]) {
            [input removeTapOnBus:0];
            deactivate_recording();
            dprintf(stderr_fd, "%s: cannot start the microphone: %s\n", name, failure.localizedDescription.UTF8String);
            return 1;
        }
        request = buffers;
    }
    request.shouldReportPartialResults = NO;
    request.requiresOnDeviceRecognition = on_device;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block SFSpeechRecognitionResult *final = nil;
    __block NSString *failure = nil;
    SFSpeechRecognitionTask *task = [recognizer recognitionTaskWithRequest:request
            resultHandler:^(SFSpeechRecognitionResult *result, NSError *error) {
        if (result.isFinal || error != nil) {
            if (final == nil && failure == nil) {
                final = result;
                failure = result == nil ? error.localizedDescription : nil;
                dispatch_semaphore_signal(done);
            }
        }
    }];
    bool finished;
    if (engine != nil) {
        // Listen for the given time, then let the recogniser finish.
        finished = guest_wait(done, seconds);
        [engine stop];
        [engine.inputNode removeTapOnBus:0];
        [(SFSpeechAudioBufferRecognitionRequest *) request endAudio];
        deactivate_recording();
        if (!finished && !guest_cancelled())
            finished = guest_wait(done, 15);
    } else {
        finished = guest_wait(done, 120);
    }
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
    guest_print_json(stdout_fd, @{@"text": final.bestTranscription.formattedString ?: @"", @"segments": segments,
            @"on_device": @(on_device), @"language": recognizer.locale.localeIdentifier ?: @""});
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
    // Permission check point: capability "say", target "voices", after parsing.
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

#endif
