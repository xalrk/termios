/*
 * ios-app-build mini-SDK: runtime support for @available checks, written for
 * this project. Clang turns `if (@available(iOS 16.0, *))` into a call to
 * __isPlatformVersionAtLeast, which Xcode's toolchain provides in compiler-rt.
 * Alpine ships no compiler-rt for Apple targets, so ios-app-build links this
 * file into every app. It asks dyld through _availability_version_check, a
 * dyld entry point available since iOS 13 (declared in dyld's open-source
 * headers as taking a count and an array of platform/version pairs).
 */
#include <stdint.h>

typedef struct {
    uint32_t platform;
    uint32_t version;
} minisdk_build_version;

extern _Bool _availability_version_check(uint32_t count, minisdk_build_version versions[]);

__attribute__((visibility("hidden"))) int32_t
__isPlatformVersionAtLeast(uint32_t platform, uint32_t major, uint32_t minor, uint32_t subminor) {
    minisdk_build_version wanted = {platform, (major << 16) | ((minor & 0xFF) << 8) | (subminor & 0xFF)};
    return _availability_version_check(1, &wanted);
}
