// Guest commands that report on or use the device itself.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <AVFoundation/AVFoundation.h>
#import <CoreHaptics/CoreHaptics.h>
#include <os/proc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#import "GuestCommandsSupport.h"
#import "GuestPure.h"
#import "KeepAlive.h"

// --- termios info ---

static NSString *sysctl_string(const char *name) {
    char value[256];
    size_t size = sizeof(value);
    if (sysctlbyname(name, value, &size, NULL, 0) != 0 || size == 0)
        return nil;
    value[sizeof(value) - 1] = '\0';
    return @(value);
}

static NSString *thermal_state_name(NSProcessInfoThermalState state) {
    switch (state) {
        case NSProcessInfoThermalStateNominal: return @"nominal";
        case NSProcessInfoThermalStateFair: return @"fair";
        case NSProcessInfoThermalStateSerious: return @"serious";
        case NSProcessInfoThermalStateCritical: return @"critical";
    }
    return @"unknown";
}

static NSString *battery_state_name(UIDeviceBatteryState state) {
    switch (state) {
        case UIDeviceBatteryStateUnplugged: return @"unplugged";
        case UIDeviceBatteryStateCharging: return @"charging";
        case UIDeviceBatteryStateFull: return @"full";
        case UIDeviceBatteryStateUnknown: break;
    }
    return @"unknown";
}

int guest_info_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        guest_printf(stdout_fd, "usage: %s\nPrints device and app facts as one JSON object.\n", name);
        return 0;
    }
    if (argc != 1) {
        guest_printf(stderr_fd, "usage: %s\n", name);
        return GUEST_EXIT_USAGE;
    }
    @autoreleasepool {
        NSMutableDictionary *info = [NSMutableDictionary dictionary];
        NSProcessInfo *process = NSProcessInfo.processInfo;
        NSDictionary *bundle = NSBundle.mainBundle.infoDictionary;
        info[@"model"] = sysctl_string("hw.machine") ?: [NSNull null];
        info[@"app_version"] = bundle[@"CFBundleShortVersionString"] ?: [NSNull null];
        info[@"app_build"] = bundle[@"CFBundleVersion"] ?: [NSNull null];
        info[@"physical_memory"] = @(process.physicalMemory);
        info[@"available_memory"] = @(os_proc_available_memory());
        info[@"processor_count"] = @(process.processorCount);
        info[@"active_processor_count"] = @(process.activeProcessorCount);
        info[@"thermal_state"] = thermal_state_name(process.thermalState);
        info[@"low_power_mode"] = @(process.isLowPowerModeEnabled);

        // UIDevice belongs to the main thread. Battery monitoring is enabled
        // only for this reading and then restored.
        __block NSString *systemName = nil, *systemVersion = nil, *batteryState = nil;
        __block float batteryLevel = -1;
        guest_on_main(5, ^{
            UIDevice *device = UIDevice.currentDevice;
            systemName = device.systemName;
            systemVersion = device.systemVersion;
            BOOL monitoring = device.batteryMonitoringEnabled;
            device.batteryMonitoringEnabled = YES;
            batteryLevel = device.batteryLevel;
            batteryState = battery_state_name(device.batteryState);
            device.batteryMonitoringEnabled = monitoring;
        });
        info[@"system_name"] = systemName ?: [NSNull null];
        info[@"system_version"] = systemVersion ?: [NSNull null];
        info[@"battery_level"] = batteryLevel >= 0 ? @(batteryLevel) : [NSNull null];
        info[@"battery_state"] = batteryState ?: @"unknown";

        NSDictionary *volume = [NSFileManager.defaultManager attributesOfFileSystemForPath:NSHomeDirectory() error:nil];
        info[@"disk_free"] = volume[NSFileSystemFreeSize] ?: [NSNull null];
        info[@"disk_total"] = volume[NSFileSystemSize] ?: [NSNull null];
        NSNumber *important = [[NSURL fileURLWithPath:NSHomeDirectory()]
                resourceValuesForKeys:@[NSURLVolumeAvailableCapacityForImportantUsageKey] error:nil]
                [NSURLVolumeAvailableCapacityForImportantUsageKey];
        info[@"disk_available_for_important_usage"] = important ?: [NSNull null];

        info[@"keepalive"] = @(keepalive_held());
        info[@"commands"] = guest_command_versions();
        info[@"features_version"] = @GUEST_FEATURES_VERSION;
        info[@"features"] = guest_command_features();
        guest_print_json(stdout_fd, info);
    }
    return 0;
}

// --- termios haptic ---

// Continuous vibrations through Core Haptics share one engine, and a new one
// replaces the one playing. Together they may last HAPTIC_BUDGET seconds in
// any HAPTIC_WINDOW seconds, so that no guest program keeps the phone
// vibrating without a break. Main thread only.
#define HAPTIC_WINDOW 10.0
#define HAPTIC_BUDGET 5.0
#define HAPTIC_SPANS 128
static CHHapticEngine *haptic_engine;
static id<CHHapticPatternPlayer> haptic_player;
static unsigned haptic_plays;
// When each recent vibration started and ended (or will end).
static CFAbsoluteTime haptic_spans[HAPTIC_SPANS][2];
static int haptic_span_count;

// A continuous vibration of up to *seconds and the given strength (0 to 1);
// nil when it plays, with *seconds cut to what the budget leaves, else why
// not. The engine stops itself shortly after the last vibration ends.
static NSString *play_continuous_haptic(double *seconds, float intensity) {
    if (!CHHapticEngine.capabilitiesForHardware.supportsHaptics)
        return @"this device cannot play a haptic of a chosen length";
    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
    if (haptic_player != nil) {
        [haptic_player stopAtTime:CHHapticTimeImmediate error:nil];
        haptic_player = nil;
    }
    // The vibration time used in the last HAPTIC_WINDOW seconds; the one
    // just stopped counts until now.
    double used = 0;
    int kept = 0;
    for (int i = 0; i < haptic_span_count; i++) {
        CFAbsoluteTime start = haptic_spans[i][0], end = MIN(haptic_spans[i][1], now);
        if (end <= now - HAPTIC_WINDOW)
            continue;
        haptic_spans[kept][0] = start;
        haptic_spans[kept][1] = end;
        kept++;
        used += end - MAX(start, now - HAPTIC_WINDOW);
    }
    haptic_span_count = kept;
    double left = HAPTIC_BUDGET - used;
    if (left < 0.05)
        return [NSString stringWithFormat:@"no vibration: at most %g s of it in any %g s; try again in a moment",
                HAPTIC_BUDGET, HAPTIC_WINDOW];
    if (*seconds > left)
        *seconds = left;
    NSError *error = nil;
    if (haptic_engine == nil) {
        haptic_engine = [[CHHapticEngine alloc] initAndReturnError:&error];
        haptic_engine.playsHapticsOnly = YES;
    }
    if (haptic_engine == nil || ![haptic_engine startAndReturnError:&error]) {
        haptic_engine = nil;
        return error.localizedDescription ?: @"the haptic engine did not start";
    }
    CHHapticEngine *engine = haptic_engine;
    CHHapticEvent *event = [[CHHapticEvent alloc] initWithEventType:CHHapticEventTypeHapticContinuous parameters:@[
        [[CHHapticEventParameter alloc] initWithParameterID:CHHapticEventParameterIDHapticIntensity value:intensity],
        [[CHHapticEventParameter alloc] initWithParameterID:CHHapticEventParameterIDHapticSharpness value:0.5],
    ] relativeTime:0 duration:*seconds];
    CHHapticPattern *pattern = [[CHHapticPattern alloc] initWithEvents:@[event] parameters:@[] error:&error];
    id<CHHapticPatternPlayer> player = pattern != nil ? [engine createPlayerWithPattern:pattern error:&error] : nil;
    unsigned play = ++haptic_plays;
    if (player == nil || ![player startAtTime:CHHapticTimeImmediate error:&error]) {
        [engine stopWithCompletionHandler:nil];
        return error.localizedDescription ?: @"the haptic did not play";
    }
    haptic_player = player;
    if (haptic_span_count == HAPTIC_SPANS) {
        memmove(haptic_spans, haptic_spans + 1, sizeof(haptic_spans[0]) * (HAPTIC_SPANS - 1));
        haptic_span_count--;
    }
    haptic_spans[haptic_span_count][0] = now;
    haptic_spans[haptic_span_count][1] = now + *seconds;
    haptic_span_count++;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t) ((*seconds + 0.25) * NSEC_PER_SEC)),
            dispatch_get_main_queue(), ^{
        // Unless a later vibration took over the engine.
        if (play != haptic_plays)
            return;
        haptic_player = nil;
        [engine stopWithCompletionHandler:nil];
    });
    return nil;
}

static void haptic_usage(int fd, const char *name) {
    guest_printf(fd, "usage: %s [light|medium|heavy|success|warning|error]\n"
            "       %s -d MS [light|medium|heavy]\n", name, name);
}

int guest_haptic_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        haptic_usage(stdout_fd, name);
        guest_printf(stdout_fd, "Plays a haptic feedback pattern (default medium). -d (--duration) vibrates\n"
                "for MS milliseconds (1 to %d) instead, as strongly as light, medium or heavy,\n"
                "and returns while it plays; it replaces a vibration still playing, and all\n"
                "of them together last at most %g s in any %g s.\n", GUEST_HAPTIC_MAX_MS, HAPTIC_BUDGET,
                HAPTIC_WINDOW);
        return 0;
    }
    static const struct guest_long_option long_options[] = {
        {"duration", "-d", true}, {NULL, NULL, false},
    };
    char *mapped[2 * argc + 1];
    argc = guest_map_long_options(argc, argv, "d:", long_options, mapped);
    __block long ms = 0;
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, mapped, "d:", ^bool(char option, const char *value) {
        return option == 'd' && guest_parse_haptic_ms(value, &ms);
    }, positional);
    const char *kind = count == 1 ? positional[0] : "medium";
    static const char *const kinds[] = {"light", "medium", "heavy", "success", "warning", "error"};
    int index = -1;
    for (int i = 0; i < 6; i++) {
        if (strcmp(kind, kinds[i]) == 0)
            index = i;
    }
    if (count < 0 || count > 1 || index < 0 || (ms > 0 && index > 2)) {
        haptic_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    // Haptics play only while the app is in the foreground.
    bool active = guest_foreground(3);
    if (active && ms > 0) {
        __block NSString *failure = @"the haptic engine did not answer";
        __block double seconds = ms / 1000.0;
        static const float strengths[] = {0.4f, 0.7f, 1.0f};
        guest_on_main(3, ^{
            failure = play_continuous_haptic(&seconds, strengths[index]);
        });
        if (failure != nil) {
            guest_printf(stderr_fd, "%s: %s\n", name, failure.UTF8String);
            return 1;
        }
        if (seconds < ms / 1000.0 - 0.0005)
            guest_printf(stderr_fd, "%s: vibrating for %ld ms only: at most %g s of it in any %g s\n", name,
                    (long) (seconds * 1000), HAPTIC_BUDGET, HAPTIC_WINDOW);
        return 0;
    }
    if (active) guest_on_main(2, ^{
        if (index < 3) {
            UIImpactFeedbackStyle styles[] = {UIImpactFeedbackStyleLight, UIImpactFeedbackStyleMedium,
                    UIImpactFeedbackStyleHeavy};
            UIImpactFeedbackGenerator *generator = [[UIImpactFeedbackGenerator alloc] initWithStyle:styles[index]];
            [generator impactOccurred];
        } else {
            UINotificationFeedbackType types[] = {UINotificationFeedbackTypeSuccess,
                    UINotificationFeedbackTypeWarning, UINotificationFeedbackTypeError};
            [[UINotificationFeedbackGenerator new] notificationOccurred:types[index - 3]];
        }
    });
    if (!active) {
        guest_printf(stderr_fd, "%s: Termios is not in the foreground\n", name);
        return GUEST_EXIT_BACKGROUND;
    }
    return 0;
}

// --- termios say ---

// One synthesizer for all speech, so concurrent commands queue their text
// instead of talking over each other. Main thread only.
@interface TermiosSpeaker : NSObject <AVSpeechSynthesizerDelegate>
@property AVSpeechSynthesizer *synthesizer;
@property NSMapTable<AVSpeechUtterance *, void (^)(BOOL)> *waiting;
@property NSUInteger pending;
@end

static TermiosSpeaker *speaker;

@implementation TermiosSpeaker

- (void)ended:(AVSpeechUtterance *)utterance finished:(BOOL)finished {
    void (^done)(BOOL) = [self.waiting objectForKey:utterance];
    [self.waiting removeObjectForKey:utterance];
    if (self.pending > 0 && --self.pending == 0)
        keepalive_audio_session_end_use();
    guest_audio_release();
    if (done != nil)
        done(finished);
}

- (void)speechSynthesizer:(AVSpeechSynthesizer *)synthesizer didFinishSpeechUtterance:(AVSpeechUtterance *)utterance {
    dispatch_async(dispatch_get_main_queue(), ^{
        [self ended:utterance finished:YES];
    });
}

- (void)speechSynthesizer:(AVSpeechSynthesizer *)synthesizer didCancelSpeechUtterance:(AVSpeechUtterance *)utterance {
    dispatch_async(dispatch_get_main_queue(), ^{
        [self ended:utterance finished:NO];
    });
}

@end

static void say_usage(int fd, const char *name) {
    guest_printf(fd, "usage: %s [-n] [-r RATE] [-p PITCH] [-l LANGUAGE] [-v VOICE] [TEXT...]\n"
            "       %s --stop\n", name, name);
}

int guest_say_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        say_usage(stdout_fd, name);
        guest_printf(stdout_fd, "Speaks the text, or stdin when no TEXT is given. RATE is 0.0 to 1.0\n"
                "(default 0.5); PITCH is 0.5 to 2.0 (default 1.0); LANGUAGE is a code such as\n"
                "en-US; VOICE is an identifier or name from termios voices. -n returns without\n"
                "waiting. --stop ends all speech at once. Speech works while Termios is in the\n"
                "foreground.\n");
        return 0;
    }
    static const struct guest_long_option long_options[] = {
        {"stop", "-S", false}, {NULL, NULL, false},
    };
    char *mapped[2 * argc + 1];
    argc = guest_map_long_options(argc, argv, "r:l:p:v:", long_options, mapped);
    __block bool wait = true, stop = false;
    __block double rate = AVSpeechUtteranceDefaultSpeechRate, pitch = 1;
    __block const char *language = NULL, *voiceName = NULL;
    char *words[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, mapped, "nr:l:p:v:S", ^bool(char option, const char *value) {
        if (option == 'n') {
            wait = false;
        } else if (option == 'S') {
            stop = true;
        } else if (option == 'l') {
            language = value;
        } else if (option == 'v') {
            voiceName = value;
        } else if (option == 'p') {
            char *end = NULL;
            pitch = strtod(value, &end);
            return end != value && *end == '\0' && pitch >= 0.5 && pitch <= 2;
        } else {
            char *end = NULL;
            rate = strtod(value, &end);
            return end != value && *end == '\0' && rate >= 0 && rate <= 1;
        }
        return true;
    }, words);
    if (count < 0 || (stop && (count > 0 || argc > 2))) {
        say_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
    }
    if (stop) {
        // Speech queued by every termios say ends; each waiting command
        // exits 1, as for interrupted speech.
        guest_on_main(3, ^{
            [speaker.synthesizer stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];
        });
        return 0;
    }
    @autoreleasepool {
        NSString *text;
        if (count > 0) {
            NSMutableArray<NSString *> *parts = [NSMutableArray array];
            for (int i = 0; i < count; i++)
                [parts addObject:guest_string(words[i])];
            text = [parts componentsJoinedByString:@" "];
        } else {
            NSData *data = stdin_fd >= 0 ? guest_read_fd(stdin_fd, (size_t) 1 << 20) : nil;
            if (data == nil) {
                guest_printf(stderr_fd, "%s: no TEXT given and stdin is not readable; pipe text into it\n", name);
                return GUEST_EXIT_USAGE;
            }
            text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?:
                    [[NSString alloc] initWithData:data encoding:NSISOLatin1StringEncoding];
        }
        // Empty speech may never report its end.
        if ([text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet].length == 0) {
            guest_printf(stderr_fd, "%s: nothing to say\n", name);
            return GUEST_EXIT_USAGE;
        }
        AVSpeechUtterance *utterance = [AVSpeechUtterance speechUtteranceWithString:text];
        utterance.rate = AVSpeechUtteranceMinimumSpeechRate +
                (float) rate * (AVSpeechUtteranceMaximumSpeechRate - AVSpeechUtteranceMinimumSpeechRate);
        utterance.pitchMultiplier = (float) pitch;
        if (voiceName != NULL) {
            NSArray<AVSpeechSynthesisVoice *> *all = AVSpeechSynthesisVoice.speechVoices;
            NSMutableArray<NSDictionary *> *described = [NSMutableArray arrayWithCapacity:all.count];
            for (AVSpeechSynthesisVoice *voice in all)
                [described addObject:@{@"identifier": voice.identifier ?: @"", @"name": voice.name ?: @"",
                        @"language": voice.language ?: @""}];
            NSUInteger index = guest_voice_index(described, guest_string(voiceName),
                    language != NULL ? guest_string(language) : nil);
            if (index == NSNotFound) {
                guest_printf(stderr_fd, "%s: no voice %s%s%s (see termios voices)\n", name, voiceName,
                        language != NULL ? " for language " : "", language != NULL ? language : "");
                return GUEST_EXIT_USAGE;
            }
            utterance.voice = all[index];
        } else if (language != NULL) {
            utterance.voice = [AVSpeechSynthesisVoice voiceWithLanguage:guest_string(language)];
            if (utterance.voice == nil) {
                guest_printf(stderr_fd, "%s: no voice for language %s\n", name, language);
                return GUEST_EXIT_USAGE;
            }
        }
        // Without the audio background mode, speech needs the foreground.
        if (!guest_foreground(3)) {
            guest_printf(stderr_fd, "%s: Termios is not in the foreground\n", name);
            return GUEST_EXIT_BACKGROUND;
        }
        dispatch_semaphore_t spoken = dispatch_semaphore_create(0);
        __block BOOL finished = NO;
        __block NSString *audioError = nil;
        __block BOOL started = NO, busy = NO;
        dispatch_semaphore_t queued = dispatch_semaphore_create(0);
        dispatch_async(dispatch_get_main_queue(), ^{
            // Playback speaks even with the silent switch on; the session is
            // released when the last queued speech ends.
            // A recording keeps the session to itself (released in ended:).
            if (!guest_audio_claim(false)) {
                busy = YES;
                dispatch_semaphore_signal(queued);
                return;
            }
            // The session is shared with the keep-alive: one use spans the
            // queued speech, from the first utterance until the last ends.
            NSString *failure = nil;
            if ((speaker == nil || speaker.pending == 0) &&
                    !keepalive_audio_session_begin_use(KeepAliveAudioUseSpeech, &failure)) {
                guest_audio_release();
                audioError = failure ?: @"audio session refused";
                dispatch_semaphore_signal(queued);
                return;
            }
            if (speaker == nil) {
                speaker = [TermiosSpeaker new];
                speaker.synthesizer = [AVSpeechSynthesizer new];
                speaker.synthesizer.delegate = speaker;
                speaker.waiting = [NSMapTable strongToStrongObjectsMapTable];
            }
            speaker.pending++;
            if (wait) {
                [speaker.waiting setObject:^(BOOL completed) {
                    finished = completed;
                    dispatch_semaphore_signal(spoken);
                } forKey:utterance];
            }
            [speaker.synthesizer speakUtterance:utterance];
            started = YES;
            dispatch_semaphore_signal(queued);
        });
        if (!guest_wait(queued, 10)) {
            if (guest_cancelled())
                return 1;
            guest_printf(stderr_fd, "%s: speech did not start\n", name);
            return GUEST_EXIT_TIMEOUT;
        }
        if (busy) {
            guest_printf(stderr_fd, "%s: the microphone is recording; try again when it stops\n", name);
            return GUEST_EXIT_BUSY;
        }
        if (!started) {
            guest_printf(stderr_fd, "%s: cannot start audio: %s\n", name, audioError.UTF8String);
            return 1;
        }
        if (!wait)
            return 0;
        // Generous limit in case the system never reports the end of speech;
        // earlier queued speech counts towards it.
        if (!guest_wait(spoken, 60 + (double) text.length / 5)) {
            if (guest_cancelled()) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    [speaker.synthesizer stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];
                });
                return 1;
            }
            guest_printf(stderr_fd, "%s: speech did not finish\n", name);
            return GUEST_EXIT_TIMEOUT;
        }
        return finished ? 0 : 1;
    }
}

#endif
