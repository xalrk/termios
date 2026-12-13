// Checks the mount point rules in app/MountPointPolicy.h.
// cc -Wall -Wextra -Werror -I app tests/mounts/mount-point-policy.c -o policy && ./policy

#include <stdio.h>
#include "MountPointPolicy.h"

static const struct {
    const char *path;
    const char *home;
    enum mount_point_class expected;
} cases[] = {
    {"/mnt/src", NULL, MOUNT_POINT_ALLOWED},
    {"/mnt/a/b", NULL, MOUNT_POINT_ALLOWED},
    {"/media/usb", NULL, MOUNT_POINT_ALLOWED},
    {"/root/src", NULL, MOUNT_POINT_ALLOWED},
    // Below /root for root only: a program of another user never places a
    // folder over root's files.
    {"/root/.ssh", "/home/me", MOUNT_POINT_FORBIDDEN},
    {"/root/.local/state/termios/keep", "/home/me", MOUNT_POINT_FORBIDDEN},
    {"/root", "/home/me", MOUNT_POINT_FORBIDDEN},
    {"/home/me/src", "/home/me", MOUNT_POINT_ALLOWED},
    {"/home/me/a/b", "/home/me", MOUNT_POINT_ALLOWED},
    // The user directories themselves would be shadowed.
    {"/mnt", NULL, MOUNT_POINT_NEEDS_WARNING},
    {"/root", NULL, MOUNT_POINT_NEEDS_WARNING},
    {"/home/me", "/home/me", MOUNT_POINT_NEEDS_WARNING},
    // Elsewhere only after a warning.
    {"/home/other/src", "/home/me", MOUNT_POINT_NEEDS_WARNING},
    {"/home/me/src", NULL, MOUNT_POINT_NEEDS_WARNING},
    {"/srv/data", NULL, MOUNT_POINT_NEEDS_WARNING},
    {"/opt/tools", NULL, MOUNT_POINT_NEEDS_WARNING},
    {"/mnt2/x", NULL, MOUNT_POINT_NEEDS_WARNING},
    {"/rootfs/x", NULL, MOUNT_POINT_NEEDS_WARNING},
    // Never: the root and the system directories, at any depth.
    {"/", NULL, MOUNT_POINT_FORBIDDEN},
    {"/etc", NULL, MOUNT_POINT_FORBIDDEN},
    {"/etc/periodic/15min", NULL, MOUNT_POINT_FORBIDDEN},
    {"/bin", NULL, MOUNT_POINT_FORBIDDEN},
    {"/sbin/x", NULL, MOUNT_POINT_FORBIDDEN},
    {"/usr/local/sbin", NULL, MOUNT_POINT_FORBIDDEN},
    {"/usr/local/bin", "/usr/local", MOUNT_POINT_FORBIDDEN},
    {"/lib/x", NULL, MOUNT_POINT_FORBIDDEN},
    {"/proc/self", NULL, MOUNT_POINT_FORBIDDEN},
    {"/dev/shm", NULL, MOUNT_POINT_FORBIDDEN},
    {"/run/termios", NULL, MOUNT_POINT_FORBIDDEN},
    {"/tmp/x", NULL, MOUNT_POINT_FORBIDDEN},
    {"/var/spool/cron", NULL, MOUNT_POINT_FORBIDDEN},
    // A home inside a system directory grants nothing.
    {"/etc/me/src", "/etc/me", MOUNT_POINT_FORBIDDEN},
    {"/var/lib/me/src", "/var/lib/me", MOUNT_POINT_FORBIDDEN},
    {"/home/me/src", "/", MOUNT_POINT_NEEDS_WARNING},
    // Paths that are not normalized never pass.
    {"mnt/src", NULL, MOUNT_POINT_FORBIDDEN},
    {"/mnt/src/", NULL, MOUNT_POINT_FORBIDDEN},
    {"/mnt//src", NULL, MOUNT_POINT_FORBIDDEN},
    {"/mnt/./src", NULL, MOUNT_POINT_FORBIDDEN},
    {"/mnt/../etc", NULL, MOUNT_POINT_FORBIDDEN},
    {"/root/..", NULL, MOUNT_POINT_FORBIDDEN},
    {"", NULL, MOUNT_POINT_FORBIDDEN},
    // Non-ASCII names have several byte spellings the host treats as one.
    {"/mnt/Caf\xc3\xa9", NULL, MOUNT_POINT_FORBIDDEN},
    {"/mnt/Cafe\xcc\x81", NULL, MOUNT_POINT_FORBIDDEN},
};

int main(void) {
#ifdef MOUNT_POINT_HAS_OWNER_RULE
    // Outside /mnt and /media a program that is not root must own the folder.
    if (mount_point_needs_owner("/mnt/x") || mount_point_needs_owner("/media/usb") ||
            !mount_point_needs_owner("/home/me/x") || !mount_point_needs_owner("/srv/x")) {
        printf("FAIL mount_point_needs_owner\n");
        return 1;
    }
#endif
    static const char *const names[] = {"allowed", "needs warning", "forbidden"};
    int failures = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        enum mount_point_class got = mount_point_classify(cases[i].path, cases[i].home);
        if (got != cases[i].expected) {
            printf("FAIL %s (home %s): %s, expected %s\n", cases[i].path, cases[i].home ? cases[i].home : "none",
                    names[got], names[cases[i].expected]);
            failures++;
        }
    }
    printf("%zu mount point cases, %d failures\n", sizeof(cases) / sizeof(cases[0]), failures);

    // Launch and refresh: bound only when ready and safe mode is off; the
    // link of an earlier launch is parked in every other case.
    static const struct {
        bool safe_mode;
        enum mount_source_state state;
        enum mount_point_action expected;
    } launches[] = {
        {false, MOUNT_SOURCE_READY, MOUNT_POINT_BIND},
        {false, MOUNT_SOURCE_PENDING, MOUNT_POINT_PARK},
        {false, MOUNT_SOURCE_FAILED, MOUNT_POINT_PARK},
        {true, MOUNT_SOURCE_READY, MOUNT_POINT_PARK},
        {true, MOUNT_SOURCE_PENDING, MOUNT_POINT_PARK},
        {true, MOUNT_SOURCE_FAILED, MOUNT_POINT_PARK},
    };
    int launch_failures = 0;
    for (size_t i = 0; i < sizeof(launches) / sizeof(launches[0]); i++) {
        if (mount_point_launch_action(launches[i].safe_mode, launches[i].state) != launches[i].expected) {
            printf("FAIL launch case %zu (safe mode %d, state %d)\n", i, launches[i].safe_mode, launches[i].state);
            launch_failures++;
        }
    }
    printf("%zu launch cases, %d failures\n", sizeof(launches) / sizeof(launches[0]), launch_failures);
    failures += launch_failures;
    return failures != 0;
}
