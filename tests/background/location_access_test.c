// Tests for app/LocationAccess.h. Build and run with tests/background/run.sh.

#include <stdio.h>
#include "LocationAccess.h"

static int failures;

static void expect(const char *name, bool got, bool want) {
    if (got != want) {
        printf("FAIL %s: got %d, want %d\n", name, got, want);
        failures++;
    }
}

int main(void) {
    const struct location_permission_now allowed = {.without_asking = true, .departures = 3};
    const struct location_permission_now asks = {.without_asking = false, .departures = 3};
    const struct location_permission_now left = {.without_asking = false, .departures = 4};
    const struct location_permission_now left_always = {.without_asking = true, .departures = 4};
    const struct location_permission_now off = {.off = true, .departures = 3};
    // A policy that changes while it is read never lets Off through.
    const struct location_permission_now off_and_allowed = {.without_asking = true, .off = true, .departures = 3};

    expect("standing goes on", location_access_continues(LOCATION_APPROVAL_STANDING, 3, &allowed), true);
    expect("standing ends when a question is needed again",
            location_access_continues(LOCATION_APPROVAL_STANDING, 3, &asks), false);
    expect("standing goes on in the background with Always Allow",
            location_access_continues(LOCATION_APPROVAL_STANDING, 3, &left_always), true);
    expect("standing ends with the grant on leaving",
            location_access_continues(LOCATION_APPROVAL_STANDING, 3, &left), false);
    expect("standing ends when off", location_access_continues(LOCATION_APPROVAL_STANDING, 3, &off), false);
    expect("off comes first", location_access_continues(LOCATION_APPROVAL_STANDING, 3, &off_and_allowed), false);

    expect("once reads although a new open asks",
            location_access_continues(LOCATION_APPROVAL_ONCE, 3, &asks), true);
    expect("once ends on leaving", location_access_continues(LOCATION_APPROVAL_ONCE, 3, &left), false);
    expect("once ends when Termios was left during the question",
            location_access_continues(LOCATION_APPROVAL_ONCE, 2, &asks), false);
    expect("once ends when off", location_access_continues(LOCATION_APPROVAL_ONCE, 3, &off), false);
    expect("once ends when off, whatever else is said",
            location_access_continues(LOCATION_APPROVAL_ONCE, 3, &off_and_allowed), false);

    // A watch asks before it starts, so the count is from before its question.
    expect("a watch approved once ends on leaving, with the keep-alive too",
            location_access_continues(LOCATION_APPROVAL_ONCE, 3, &left_always), false);

    expect("the command decides for itself", location_access_continues(LOCATION_APPROVAL_COMMAND, 0, &off), true);

    expect("no reader and no keep-alive", location_updates_wanted(0, false), false);
    expect("a reader", location_updates_wanted(1, false), true);
    expect("the keep-alive alone", location_updates_wanted(0, true), true);

    if (failures == 0)
        printf("location access: ok\n");
    return failures != 0;
}
