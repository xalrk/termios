// Guest commands that report on or use the device itself.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <os/proc.h>
#include <stdio.h>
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

#endif
