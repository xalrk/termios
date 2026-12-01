// Guest commands that report on or use the device itself.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <AVFoundation/AVFoundation.h>
#include <os/proc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#import "GuestCommandsSupport.h"
#include "LocationKeepAlive.h"

// --- termios-info ---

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
        dprintf(stdout_fd, "usage: %s\nPrints device and app facts as one JSON object.\n", name);
        return 0;
    }
    if (argc != 1) {
        dprintf(stderr_fd, "usage: %s\n", name);
        return GUEST_EXIT_USAGE;
    }
    // Permission check point: capability "info", target "device", after
    // parsing and before anything is read.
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

        struct location_keepalive_state keepalive;
        location_keepalive_get(&keepalive);
        info[@"keepalive"] = @(keepalive.enabled);
        info[@"commands"] = guest_command_versions();
        info[@"features_version"] = @GUEST_FEATURES_VERSION;
        info[@"features"] = guest_command_features();
        guest_print_json(stdout_fd, info);
    }
    return 0;
}

// --- termios-haptic ---

int guest_haptic_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        dprintf(stdout_fd, "usage: %s [light|medium|heavy|success|warning|error]\n"
                "Plays a haptic feedback pattern (default medium).\n", name);
        return 0;
    }
    char *positional[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "", ^bool(char option, const char *value) {
        return false;
    }, positional);
    const char *kind = count == 1 ? positional[0] : "medium";
    static const char *const kinds[] = {"light", "medium", "heavy", "success", "warning", "error"};
    int index = -1;
    for (int i = 0; i < 6; i++) {
        if (strcmp(kind, kinds[i]) == 0)
            index = i;
    }
    // Permission check point: capability "haptic", target the pattern, after
    // parsing (just below) and before anything is played.
    if (count < 0 || count > 1 || index < 0) {
        dprintf(stderr_fd, "usage: %s [light|medium|heavy|success|warning|error]\n", name);
        return GUEST_EXIT_USAGE;
    }
    // Haptics play only while the app is in the foreground.
    bool active = guest_foreground(3);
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
        dprintf(stderr_fd, "%s: TermiOS is not in the foreground\n", name);
        return GUEST_EXIT_BACKGROUND;
    }
    return 0;
}

// --- termios-say ---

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
        [AVAudioSession.sharedInstance setActive:NO
                                     withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation error:nil];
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
    dprintf(fd, "usage: %s [-n] [-r RATE] [-l LANGUAGE] [TEXT...]\n", name);
}

int guest_say_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        say_usage(stdout_fd, name);
        dprintf(stdout_fd, "Speaks the text, or stdin when no TEXT is given. RATE is 0.0 to 1.0\n"
                "(default 0.5); LANGUAGE is a code such as en-US; -n returns without waiting.\n"
                "Speech works while TermiOS is in the foreground.\n");
        return 0;
    }
    __block bool wait = true;
    __block double rate = AVSpeechUtteranceDefaultSpeechRate;
    __block const char *language = NULL;
    char *words[argc > 0 ? argc : 1];
    int count = guest_parse_options(argc, argv, "nr:l:", ^bool(char option, const char *value) {
        if (option == 'n') {
            wait = false;
        } else if (option == 'l') {
            language = value;
        } else {
            char *end = NULL;
            rate = strtod(value, &end);
            return end != value && *end == '\0' && rate >= 0 && rate <= 1;
        }
        return true;
    }, words);
    if (count < 0) {
        say_usage(stderr_fd, name);
        return GUEST_EXIT_USAGE;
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
                dprintf(stderr_fd, "%s: no TEXT given and stdin is not readable; pipe text into it\n", name);
                return GUEST_EXIT_USAGE;
            }
            text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?:
                    [[NSString alloc] initWithData:data encoding:NSISOLatin1StringEncoding];
        }
        // Empty speech may never report its end.
        if ([text stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet].length == 0) {
            dprintf(stderr_fd, "%s: nothing to say\n", name);
            return GUEST_EXIT_USAGE;
        }
        AVSpeechUtterance *utterance = [AVSpeechUtterance speechUtteranceWithString:text];
        utterance.rate = AVSpeechUtteranceMinimumSpeechRate +
                (float) rate * (AVSpeechUtteranceMaximumSpeechRate - AVSpeechUtteranceMinimumSpeechRate);
        if (language != NULL) {
            utterance.voice = [AVSpeechSynthesisVoice voiceWithLanguage:guest_string(language)];
            if (utterance.voice == nil) {
                dprintf(stderr_fd, "%s: no voice for language %s\n", name, language);
                return GUEST_EXIT_USAGE;
            }
        }
        // Permission check point: capability "say", target the text length,
        // after parsing and before any audio starts.
        // Without the audio background mode, speech needs the foreground.
        if (!guest_foreground(3)) {
            dprintf(stderr_fd, "%s: TermiOS is not in the foreground\n", name);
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
            AVAudioSession *session = AVAudioSession.sharedInstance;
            NSError *error = nil;
            if (![session setCategory:AVAudioSessionCategoryPlayback mode:AVAudioSessionModeSpokenAudio
                              options:AVAudioSessionCategoryOptionDuckOthers error:&error] ||
                    ![session setActive:YES error:&error]) {
                guest_audio_release();
                audioError = error.localizedDescription ?: @"audio session refused";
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
            dprintf(stderr_fd, "%s: speech did not start\n", name);
            return GUEST_EXIT_TIMEOUT;
        }
        if (busy) {
            dprintf(stderr_fd, "%s: the microphone is recording; try again when it stops\n", name);
            return GUEST_EXIT_BUSY;
        }
        if (!started) {
            dprintf(stderr_fd, "%s: cannot start audio: %s\n", name, audioError.UTF8String);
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
            dprintf(stderr_fd, "%s: speech did not finish\n", name);
            return GUEST_EXIT_TIMEOUT;
        }
        return finished ? 0 : 1;
    }
}

#endif
