// termios facts: what the app knows about itself, as one JSON object, for the
// self-test (termios selftest runs as a guest script that calls this) and for
// bug reports: device and OS, the signature and entitlements as actually
// present after re-signing, the app-group container, memory, data protection
// of the root filesystem, permission states, keep-alive and the background
// session. Everything is read-only and shows no prompt.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <CoreLocation/CoreLocation.h>
#import <UserNotifications/UserNotifications.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#include <os/proc.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#import "AppGroup.h"
#import "GuestCommandsSupport.h"
#import "KeepAlive.h"
#include "SigningExpiry.h"
#include "LocationKeepAlive.h"

// The entitlements embedded in the app's own code signature.
static NSDictionary *signed_entitlements(bool *signature) {
    *signature = false;
    NSString *path = NSBundle.mainBundle.executablePath;
    int fd = open(path.fileSystemRepresentation, O_RDONLY | O_CLOEXEC);
    struct stat info;
    if (fd < 0 || fstat(fd, &info) != 0) {
        if (fd >= 0)
            close(fd);
        return nil;
    }
    size_t size = (size_t) info.st_size;
    const uint8_t *file = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (file == MAP_FAILED)
        return nil;
    NSDictionary *result = nil;
    const struct mach_header_64 *header = (const struct mach_header_64 *) file;
    const struct load_command *command = (const struct load_command *) (header + 1);
    for (uint32_t i = 0; size >= sizeof(*header) && header->magic == MH_MAGIC_64 && i < header->ncmds; i++) {
        if (command->cmd == LC_CODE_SIGNATURE) {
            const struct linkedit_data_command *cs = (const struct linkedit_data_command *) command;
            if ((size_t) cs->dataoff + cs->datasize > size || cs->datasize < 12)
                break;
            *signature = true;
            const uint8_t *blob = file + cs->dataoff;
            uint32_t count = OSSwapBigToHostInt32(((const uint32_t *) blob)[2]);
            for (uint32_t j = 0; j < count && 12 + 8 * (j + 1) <= cs->datasize; j++) {
                uint32_t offset = OSSwapBigToHostInt32(((const uint32_t *) (blob + 12 + 8 * j))[1]);
                if (offset + 8 > cs->datasize ||
                        OSSwapBigToHostInt32(*(const uint32_t *) (blob + offset)) != 0xfade7171)
                    continue;
                uint32_t length = OSSwapBigToHostInt32(((const uint32_t *) (blob + offset))[1]);
                if (length < 8 || offset + length > cs->datasize)
                    continue;
                NSData *plist = [NSData dataWithBytes:blob + offset + 8 length:length - 8];
                id parsed = [NSPropertyListSerialization propertyListWithData:plist options:0 format:nil error:nil];
                if ([parsed isKindOfClass:NSDictionary.class])
                    result = parsed;
            }
            break;
        }
        command = (const struct load_command *) ((const char *) command + command->cmdsize);
    }
    munmap((void *) file, size);
    return result;
}

// The simulator keeps an app's entitlements in the __TEXT,__entitlements
// section of the executable rather than in its code signature.
static NSDictionary *section_entitlements(void) {
    unsigned long size = 0;
    const uint8_t *bytes = getsectiondata((const struct mach_header_64 *) _dyld_get_image_header(0), "__TEXT",
            "__entitlements", &size);
    if (bytes == NULL || size == 0)
        return nil;
    id parsed = [NSPropertyListSerialization propertyListWithData:[NSData dataWithBytes:bytes length:size]
            options:0 format:nil error:nil];
    return [parsed isKindOfClass:NSDictionary.class] ? parsed : nil;
}

static NSString *protection_of(NSString *path) {
    NSString *value = [[NSFileManager.defaultManager attributesOfItemAtPath:path error:nil] objectForKey:NSFileProtectionKey];
    return value ?: @"unknown";
}

static NSString *notification_state(UNAuthorizationStatus status) {
    switch (status) {
        case UNAuthorizationStatusNotDetermined: return @"not determined";
        case UNAuthorizationStatusDenied: return @"denied";
        case UNAuthorizationStatusAuthorized: return @"authorized";
        case UNAuthorizationStatusProvisional: return @"provisional";
        case UNAuthorizationStatusEphemeral: return @"ephemeral";
    }
    return @"unknown";
}

static NSString *location_state(int status) {
    switch (status) {
        case kCLAuthorizationStatusNotDetermined: return @"not determined";
        case kCLAuthorizationStatusRestricted: return @"restricted";
        case kCLAuthorizationStatusDenied: return @"denied";
        case kCLAuthorizationStatusAuthorizedAlways: return @"always";
        case kCLAuthorizationStatusAuthorizedWhenInUse: return @"when in use";
    }
    return @"unknown";
}

int guest_facts_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        guest_printf(stdout_fd, "usage: %s\nPrints the app's signature, entitlements, memory, data protection and\n"
                "permission states as one JSON object.\n", name);
        return 0;
    }
    if (argc != 1) {
        guest_printf(stderr_fd, "usage: %s\n", name);
        return GUEST_EXIT_USAGE;
    }
    @autoreleasepool {
        NSMutableDictionary *facts = [NSMutableDictionary dictionary];
        NSDictionary *bundle = NSBundle.mainBundle.infoDictionary;
        facts[@"format"] = @"termios-facts/1";
        char machine[64] = "";
        size_t machine_length = sizeof(machine);
        sysctlbyname("hw.machine", machine, &machine_length, NULL, 0);
        facts[@"device"] = @{@"model": @(machine), @"os": NSProcessInfo.processInfo.operatingSystemVersionString,
                @"simulator": TARGET_OS_SIMULATOR ? @YES : @NO,
                @"processors": @(NSProcessInfo.processInfo.activeProcessorCount)};
        facts[@"app"] = @{@"bundle_id": NSBundle.mainBundle.bundleIdentifier ?: [NSNull null],
                @"app_version": bundle[@"CFBundleShortVersionString"] ?: [NSNull null],
                @"app_build": bundle[@"CFBundleVersion"] ?: [NSNull null],
                @"executable": bundle[@"CFBundleExecutable"] ?: [NSNull null]};

        bool signature = false;
        NSDictionary *entitlements = signed_entitlements(&signature);
        NSString *entitlement_source = entitlements.count > 0 ? @"signature" : nil;
        if (entitlements.count == 0) {
            entitlements = section_entitlements();
            entitlement_source = entitlements != nil ? @"executable section" : nil;
        }
        NSString *application = entitlements[@"application-identifier"];
        NSString *team = entitlements[@"com.apple.developer.team-identifier"];
        if (![team isKindOfClass:NSString.class] && [application isKindOfClass:NSString.class] &&
                [application containsString:@"."])
            team = [application substringToIndex:[application rangeOfString:@"."].location];
        NSMutableDictionary *summary = [NSMutableDictionary dictionary];
        for (NSString *key in entitlements) {
            id value = entitlements[key];
            summary[key] = [NSJSONSerialization isValidJSONObject:@[value]] ? value : [value description];
        }
        // The provisioning profile's expiry: after it, a sideloaded build no
        // longer opens. None in the simulator or an App Store build.
        int64_t expiry = 0;
        NSString *profile = [NSBundle.mainBundle pathForResource:@"embedded" ofType:@"mobileprovision"];
        id profile_expires = [NSNull null];
        if (profile != nil && signing_expiry_read(profile.fileSystemRepresentation, &expiry)) {
            NSISO8601DateFormatter *iso = [NSISO8601DateFormatter new];
            profile_expires = [iso stringFromDate:[NSDate dateWithTimeIntervalSince1970:(NSTimeInterval) expiry]];
        }
        facts[@"signature"] = @{
            @"signed": @(signature),
            @"team_id": [team isKindOfClass:NSString.class] ? team : [NSNull null],
            @"application_identifier": [application isKindOfClass:NSString.class] ? application : [NSNull null],
            @"get_task_allow": @([entitlements[@"get-task-allow"] boolValue]),
            @"app_groups": entitlements[@"com.apple.security.application-groups"] ?: @[],
            @"keychain_access_groups": entitlements[@"keychain-access-groups"] ?: @[],
            @"increased_memory_limit": @([entitlements[@"com.apple.developer.kernel.increased-memory-limit"] boolValue]),
            @"extended_virtual_addressing":
                    @([entitlements[@"com.apple.developer.kernel.extended-virtual-addressing"] boolValue]),
            @"entitlements": summary,
            @"entitlements_source": entitlement_source ?: [NSNull null],
            @"profile_expires": profile_expires,
        };

        NSURL *container = ContainerURL();
        NSArray *groups = entitlements[@"com.apple.security.application-groups"];
        facts[@"app_group_container"] = @{@"group": [groups isKindOfClass:NSArray.class] && groups.count > 0 ?
                groups[0] : [NSNull null], @"resolves": container != nil ? @YES : @NO,
                @"path": container.path ?: [NSNull null]};

        // The root filesystem's data and fakefs database, which background
        // work needs while the phone is locked.
        NSMutableArray *roots = [NSMutableArray array];
        NSString *rootsDir = [container URLByAppendingPathComponent:@"roots"].path;
        for (NSString *root in [NSFileManager.defaultManager contentsOfDirectoryAtPath:rootsDir error:nil]) {
            NSString *path = [rootsDir stringByAppendingPathComponent:root];
            [roots addObject:@{@"name": root, @"data": protection_of([path stringByAppendingPathComponent:@"data"]),
                    @"database": protection_of([path stringByAppendingPathComponent:@"meta.db"])}];
        }
        facts[@"data_protection"] = @{@"roots": roots, @"documents": protection_of(
                [NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES) firstObject] ?: @"")};

        task_vm_info_data_t vm;
        mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
        bool vm_ok = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t) &vm, &count) == KERN_SUCCESS;
        size_t available = os_proc_available_memory();
        NSMutableDictionary *memory = [@{@"physical": @(NSProcessInfo.processInfo.physicalMemory),
                @"available": @(available)} mutableCopy];
        if (vm_ok) {
            memory[@"footprint"] = @(vm.phys_footprint);
            memory[@"limit_estimate"] = @(vm.phys_footprint + available);
            if (count >= TASK_VM_INFO_REV4_COUNT)
                memory[@"limit_bytes_remaining"] = @(vm.limit_bytes_remaining);
        }
        facts[@"memory"] = memory;

        struct kinfo_proc process;
        size_t length = sizeof(process);
        int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
        facts[@"debugger_attached"] = sysctl(mib, 4, &process, &length, NULL, 0) == 0 ?
                @((process.kp_proc.p_flag & P_TRACED) != 0) : [NSNull null];
        facts[@"thermal_state"] = @(NSProcessInfo.processInfo.thermalState);
        facts[@"low_power_mode"] = @(NSProcessInfo.processInfo.isLowPowerModeEnabled);

        dispatch_semaphore_t read = dispatch_semaphore_create(0);
        __block NSString *notifications = @"unknown";
        [UNUserNotificationCenter.currentNotificationCenter getNotificationSettingsWithCompletionHandler:
                ^(UNNotificationSettings *settings) {
            notifications = notification_state(settings.authorizationStatus);
            dispatch_semaphore_signal(read);
        }];
        guest_wait(read, 5);
        facts[@"notifications"] = notifications;

        struct location_keepalive_state keepalive;
        location_keepalive_get(&keepalive);
        facts[@"location"] = location_state(keepalive.authorization);
        // "enabled": a keep-alive mechanism holds the app; "disabled": Termios
        // turned the keep-alive off (safe mode).
        facts[@"keepalive"] = @{@"enabled": @(keepalive_held()), @"disabled": @(keepalive_disabled()),
                @"session": @(keepalive.session)};
        facts[@"background_sessions"] = @[[NSBundle.mainBundle.bundleIdentifier ?: @"termios"
                stringByAppendingString:@".guest-downloads"]];
        // Detection only: neither call shows the paste prompt.
        UIPasteboard *pasteboard = UIPasteboard.generalPasteboard;
        facts[@"clipboard"] = @{@"has_text": @(pasteboard.hasStrings), @"items": @(pasteboard.numberOfItems)};
        facts[@"commands"] = guest_command_versions();
        guest_print_json(stdout_fd, facts);
    }
    return 0;
}

#endif
