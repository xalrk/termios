// iPhone-width layout check for the key bar and the session tab strip,
// from app/TerminalBarLayout.h. Build and run with tests/terminal/run.sh.

#include <stdio.h>
#include "TerminalBarLayout.h"

static int failures = 0;

int main(void) {
    // Portrait widths of current iPhones (SE first generation, mini/SE, Pro Max)
    // and a landscape width with 44 pt safe areas on both sides.
    const struct { const char *name; double width; int minKeys; int minTabs; } screens[] = {
        {"320 portrait", 320, 1, 3},
        {"375 portrait", 375, 2, 4},
        {"430 portrait", 430, 4, 5},
        {"932 landscape", 932 - 2 * 44, 15, 10},
    };
    for (size_t i = 0; i < sizeof(screens) / sizeof(screens[0]); i++) {
        double strip = terminal_bar_strip_width(screens[i].width);
        int keys = terminal_strip_visible_keys(strip, TERMINAL_BAR_PHONE_KEY_WIDTH, TERMINAL_BAR_SPACING);
        int tabs = terminal_tabs_visible(screens[i].width);
        printf("%-14s key strip %5.1f pt, %2d one-character keys visible, %2d tabs visible\n",
               screens[i].name, strip, keys, tabs);
        if (keys < screens[i].minKeys) {
            printf("FAIL %s: %d keys visible, want at least %d\n", screens[i].name, keys, screens[i].minKeys);
            failures++;
        }
        if (tabs < screens[i].minTabs) {
            printf("FAIL %s: %d tabs visible, want at least %d\n", screens[i].name, tabs, screens[i].minTabs);
            failures++;
        }
    }
    // Keys must stay at least 30 pt wide, close to the 44 pt touch target
    // in height that the bar gives them.
    if (TERMINAL_BAR_PHONE_KEY_WIDTH < 30) {
        printf("FAIL keys narrower than 30 pt\n");
        failures++;
    }
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("layout_test: all passed\n");
    return 0;
}
