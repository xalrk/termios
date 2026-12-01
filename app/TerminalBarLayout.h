//
//  TerminalBarLayout.h
//
//  Sizes of the key bar and the session tab strip on iPhone, shared by
//  TerminalViewController and the layout check in tests/terminal.
//

#ifndef TERMINAL_BAR_LAYOUT_H
#define TERMINAL_BAR_LAYOUT_H

#include <math.h>

// Key bar on iPhone (TerminalViewController resizeBar, storyboard spacing).
#define TERMINAL_BAR_PHONE_PADDING 6.0
#define TERMINAL_BAR_PHONE_KEY_WIDTH 32.0
#define TERMINAL_BAR_SPACING 6.0
// Tab, Control, Escape, arrows, settings, paste, hide keyboard.
#define TERMINAL_BAR_PHONE_FIXED_KEYS 7

// Session tab strip (TerminalSessionStrip).
#define TERMINAL_TABS_PADDING 4.0
#define TERMINAL_TABS_SPACING 4.0
#define TERMINAL_TABS_TOOL_WIDTH 30.0
#define TERMINAL_TABS_MIN_TAB_WIDTH 56.0

// Width left for the scrolling keys in a bar `width` points wide (after
// safe-area insets).
static inline double terminal_bar_strip_width(double width) {
    double fixed = TERMINAL_BAR_PHONE_FIXED_KEYS * TERMINAL_BAR_PHONE_KEY_WIDTH +
        TERMINAL_BAR_PHONE_FIXED_KEYS * TERMINAL_BAR_SPACING; // a gap before each item after the first
    return width - 2 * TERMINAL_BAR_PHONE_PADDING - fixed;
}

// How many keys of `keyWidth` show at once in a strip that wide.
static inline int terminal_strip_visible_keys(double stripWidth, double keyWidth, double spacing) {
    if (stripWidth < keyWidth)
        return 0;
    return 1 + (int) floor((stripWidth - keyWidth) / (keyWidth + spacing));
}

// How many tabs of the minimum width show at once in a strip that wide.
static inline int terminal_tabs_visible(double width) {
    double room = width - 2 * TERMINAL_TABS_PADDING - 2 * (TERMINAL_TABS_TOOL_WIDTH + TERMINAL_TABS_SPACING);
    return terminal_strip_visible_keys(room, TERMINAL_TABS_MIN_TAB_WIDTH, TERMINAL_TABS_SPACING);
}

#endif
