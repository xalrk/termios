//
//  LocationAccess.h
//
//  How long a program that opened /dev/location may go on reading it, and
//  when Termios needs location updates from iOS. Plain C so it can be tested
//  off device (tests/background).
//

#ifndef LOCATION_ACCESS_H
#define LOCATION_ACCESS_H

#include <stdbool.h>

// How the use of the location was allowed.
enum location_approval {
    // termios location for one position, or a watch allowed without a
    // question: the command looks at the permission itself on every round.
    LOCATION_APPROVAL_COMMAND,
    // Without a question: the setting is Always Allow, or every program was
    // allowed for now.
    LOCATION_APPROVAL_STANDING,
    // Allow Once: for this open file or this watch only.
    LOCATION_APPROVAL_ONCE,
};

// The permission at one moment.
struct location_permission_now {
    bool without_asking;  // a new open would be allowed without a question
    bool off;             // the setting is Off, or safe mode is on
    unsigned long departures;  // how often Termios has gone to the background,
                              // or its session permissions were forgotten
};

// An answer that needed no question holds while that is still so. One open
// or watch allowed once goes on until it is closed or stopped, but no longer than Termios
// stays in the foreground, as "Allow All Programs for Now" does: the narrower
// answer never lasts longer than the wider one. departures is the count from
// before the question. Off ends both.
static inline bool location_access_continues(enum location_approval approval, unsigned long departures,
        const struct location_permission_now *now) {
    switch (approval) {
        case LOCATION_APPROVAL_COMMAND: return true;
        case LOCATION_APPROVAL_STANDING: return !now->off && now->without_asking;
        case LOCATION_APPROVAL_ONCE: return !now->off && departures == now->departures;
    }
    return false;
}

// Updates run for programs that may still read, and for the keep-alive.
static inline bool location_updates_wanted(unsigned readers, bool held_by_keepalive) {
    return readers > 0 || held_by_keepalive;
}

#endif
