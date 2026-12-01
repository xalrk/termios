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
        __block NSString *systemName, *systemVersion, *batteryState;
        __block float batteryLevel;
        dispatch_sync(dispatch_get_main_queue(), ^{
            UIDevice *device = UIDevice.currentDevice;
            systemName = device.systemName;
            systemVersion = device.systemVersion;
            BOOL monitoring = device.batteryMonitoringEnabled;
            device.batteryMonitoringEnabled = YES;
            batteryLevel = device.batteryLevel;
            batteryState = battery_state_name(device.batteryState);
            device.batteryMonitoringEnabled = monitoring;
        });
        info[@"system_name"] = systemName;
        info[@"system_version"] = systemVersion;
        info[@"battery_level"] = batteryLevel >= 0 ? @(batteryLevel) : [NSNull null];
        info[@"battery_state"] = batteryState;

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
    const char *kind = argc >= 2 ? argv[1] : "medium";
    static const char *const kinds[] = {"light", "medium", "heavy", "success", "warning", "error"};
    int index = -1;
    for (int i = 0; i < 6; i++) {
        if (strcmp(kind, kinds[i]) == 0)
            index = i;
    }
    if (argc > 2 || index < 0) {
        dprintf(stderr_fd, "usage: %s [light|medium|heavy|success|warning|error]\n", name);
        return GUEST_EXIT_USAGE;
    }
    __block BOOL active = NO;
    dispatch_sync(dispatch_get_main_queue(), ^{
        // Haptics play only while the app is in the foreground.
        active = guest_presenter() != nil;
        if (!active)
            return;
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

@interface TermiosSpeech : NSObject <AVSpeechSynthesizerDelegate>
@property AVSpeechSynthesizer *synthesizer;
@property (copy) void (^done)(BOOL finished);
@end

// Speeches stay alive until they end, including those not waited for (-n).
static NSMutableSet<TermiosSpeech *> *speeches;

@implementation TermiosSpeech

- (void)end:(BOOL)finished {
    dispatch_async(dispatch_get_main_queue(), ^{
        if (![speeches containsObject:self])
            return;
        [speeches removeObject:self];
        if (speeches.count == 0)
            [AVAudioSession.sharedInstance setActive:NO
                                         withOptions:AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation error:nil];
        if (self.done != nil)
            self.done(finished);
    });
}

- (void)speechSynthesizer:(AVSpeechSynthesizer *)synthesizer didFinishSpeechUtterance:(AVSpeechUtterance *)utterance {
    [self end:YES];
}

- (void)speechSynthesizer:(AVSpeechSynthesizer *)synthesizer didCancelSpeechUtterance:(AVSpeechUtterance *)utterance {
    [self end:NO];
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
                "(default 0.5); LANGUAGE is a code such as en-US; -n returns without waiting.\n");
        return 0;
    }
    bool wait = true;
    double rate = AVSpeechUtteranceDefaultSpeechRate;
    const char *language = NULL;
    int first = 1;
    while (first < argc && argv[first][0] == '-') {
        if (strcmp(argv[first], "--") == 0) {
            first++;
            break;
        }
        if (strcmp(argv[first], "-n") == 0) {
            wait = false;
            first++;
        } else if (strcmp(argv[first], "-r") == 0 && first + 1 < argc) {
            char *end = NULL;
            rate = strtod(argv[first + 1], &end);
            if (end == argv[first + 1] || *end != '\0' || !(rate >= 0 && rate <= 1)) {
                say_usage(stderr_fd, name);
                return GUEST_EXIT_USAGE;
            }
            first += 2;
        } else if (strcmp(argv[first], "-l") == 0 && first + 1 < argc) {
            language = argv[first + 1];
            first += 2;
        } else {
            say_usage(stderr_fd, name);
            return GUEST_EXIT_USAGE;
        }
    }
    @autoreleasepool {
        NSString *text;
        if (first < argc) {
            NSMutableArray<NSString *> *words = [NSMutableArray array];
            for (int i = first; i < argc; i++)
                [words addObject:guest_string(argv[i])];
            text = [words componentsJoinedByString:@" "];
        } else {
            NSData *data = stdin_fd >= 0 ? guest_read_fd(stdin_fd, (size_t) 1 << 20) : nil;
            if (data == nil) {
                dprintf(stderr_fd, "%s: no TEXT given and stdin is not readable; pipe text into it\n", name);
                return GUEST_EXIT_USAGE;
            }
            text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?:
                    [[NSString alloc] initWithData:data encoding:NSISOLatin1StringEncoding];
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
        dispatch_semaphore_t spoken = dispatch_semaphore_create(0);
        __block BOOL finished = NO;
        dispatch_async(dispatch_get_main_queue(), ^{
            // Playback speaks even with the silent switch on; the session is
            // released when the last speech ends.
            AVAudioSession *session = AVAudioSession.sharedInstance;
            [session setCategory:AVAudioSessionCategoryPlayback mode:AVAudioSessionModeSpokenAudio
                         options:AVAudioSessionCategoryOptionDuckOthers error:nil];
            [session setActive:YES error:nil];
            TermiosSpeech *speech = [TermiosSpeech new];
            speech.synthesizer = [AVSpeechSynthesizer new];
            speech.synthesizer.delegate = speech;
            if (wait) {
                speech.done = ^(BOOL completed) {
                    finished = completed;
                    dispatch_semaphore_signal(spoken);
                };
            }
            if (speeches == nil)
                speeches = [NSMutableSet set];
            [speeches addObject:speech];
            [speech.synthesizer speakUtterance:utterance];
        });
        if (!wait)
            return 0;
        // Generous limit in case the system never reports the end of speech.
        if (!guest_wait(spoken, 30 + (double) text.length / 5)) {
            if (guest_cancelled()) {
                dispatch_async(dispatch_get_main_queue(), ^{
                    for (TermiosSpeech *speech in speeches.allObjects)
                        [speech.synthesizer stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];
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
