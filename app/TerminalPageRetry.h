//
//  TerminalPageRetry.h
//
//  How long to wait before a terminal page that iOS ended is loaded again.
//  Plain C so it can be tested off device (tests/terminal).
//

#ifndef TERMINAL_PAGE_RETRY_H
#define TERMINAL_PAGE_RETRY_H

#include <stdbool.h>

// A page that lasted this many seconds was fine: the count starts again.
#define TERMINAL_PAGE_LASTED 60.0

// Seconds to wait after a page ended that had been loaded again failures times
// already without lasting. The page on screen comes back at once the first
// time. A hidden one can wait, but not for ever: it is what notices the bell
// and the notifications of its session. It is loaded at once when shown.
static inline double terminal_page_retry_delay(unsigned failures, bool visible) {
    double limit = visible ? 16 : 600;
    double delay = visible ? (failures == 0 ? 0 : 1) : 30;
    for (unsigned i = visible ? 1 : 0; i < failures && delay < limit; i++)
        delay *= 2;
    return delay < limit ? delay : limit;
}

#endif
