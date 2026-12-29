// Tests for app/BackgroundHold.h: background time ends exactly once in every
// order of events. Run with tests/imports/run.sh.

#include <stdio.h>
#include "BackgroundHold.h"

int main(void) {
    int failures = 0;
    // The request returns at one of three moments among the two endings (the
    // work done, the time over); one or both of the endings happen.
    for (int valid = 0; valid < 2; valid++) {
        for (int endings = 1; endings <= 2; endings++) {
            for (int granted_at = 0; granted_at <= endings; granted_at++) {
                struct background_hold hold = {0};
                int ends = 0;
                for (int step = 0; step <= endings; step++) {
                    if (step == granted_at)
                        ends += background_hold_granted(&hold, valid);
                    if (step < endings)
                        ends += background_hold_over(&hold);
                }
                if (ends != valid) {
                    printf("FAIL valid %d, %d endings, granted at %d: ended %d times\n", valid, endings, granted_at, ends);
                    failures++;
                }
            }
        }
    }
    struct background_hold running = {0};
    if (background_hold_granted(&running, true)) {
        printf("FAIL ended while the work runs\n");
        failures++;
    }
    printf("background hold: %s\n", failures ? "FAILED" : "ok");
    return failures != 0;
}
