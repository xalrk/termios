//
//  BackgroundHold.h
//
//  Background time asked of iOS for one piece of work ends exactly once:
//  when the work is done or when iOS says the time is over, whichever comes
//  first. Both can also happen before the call that asked for it returned its
//  identifier. The caller holds a lock around each call here. Plain C, so it
//  can be tested without a device (tests/imports/background_hold_test.c).
//

#ifndef BACKGROUND_HOLD_H
#define BACKGROUND_HOLD_H

#include <stdbool.h>

struct background_hold {
    bool granted;  // the identifier is known and valid
    bool over;     // the work is done, or the time is
    bool ended;
};

static inline bool background_hold_must_end(struct background_hold *hold) {
    if (!hold->granted || !hold->over || hold->ended)
        return false;
    hold->ended = true;
    return true;
}

// The request returned; valid is false when iOS gives no background time.
// True: end it now.
static inline bool background_hold_granted(struct background_hold *hold, bool valid) {
    hold->granted = valid;
    return background_hold_must_end(hold);
}

// The work is done, or the time is over. True: end it now.
static inline bool background_hold_over(struct background_hold *hold) {
    hold->over = true;
    return background_hold_must_end(hold);
}

#endif
