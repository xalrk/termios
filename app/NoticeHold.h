//
//  NoticeHold.h
//
//  When the notice after an import appears and how long it stays. The result
//  of an import waits until a window is active. A result the user has to know
//  (something was not imported, or a photo still holds its location) stays
//  until it is closed, and the next one of that kind waits for that; any
//  other leaves by itself. Plain C, so it can be tested without a device
//  (tests/imports/notice_hold_test.c).
//

#ifndef NOTICE_HOLD_H
#define NOTICE_HOLD_H

#include <stdbool.h>
#include <stddef.h>

// Lines of one kind in a notice; what is above that is only counted.
#define NOTICE_LINES 6
// Lines kept while no window is active.
#define NOTICE_WAITING_MAX 1000

enum notice_step {
    NOTICE_WAIT,          // nothing to show, or not now
    NOTICE_SHOW_BRIEFLY,
    NOTICE_SHOW_KEPT,     // until it is closed
};

// waiting: there are results not shown yet; keep: one of them has to stay;
// active: a window is active; kept_on_screen: a notice that stays is shown.
static inline enum notice_step notice_next(bool waiting, bool keep, bool active, bool kept_on_screen) {
    if (!waiting || !active || (keep && kept_on_screen))
        return NOTICE_WAIT;
    return keep ? NOTICE_SHOW_KEPT : NOTICE_SHOW_BRIEFLY;
}

// The buttons of a notice do nothing this soon after it appeared, as those of
// the app's own permission question: a tap meant for the terminal under it
// neither closes it nor replaces what is on the clipboard.
#define NOTICE_INERT_SECONDS 0.6
static inline bool notice_takes_taps(double shown_at, double now) {
    return now - shown_at >= NOTICE_INERT_SECONDS;
}

// How many of count lines are written out; the others become one more line,
// "and N more", so one that would only save a single line is not used.
static inline size_t notice_lines_listed(size_t count) {
    return count <= NOTICE_LINES ? count : NOTICE_LINES - 1;
}

#endif
