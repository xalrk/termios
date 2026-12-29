// The arrow pad's direction for a moving finger, from app/ArrowPad.h. Built
// and run by tests/terminal/run.sh.

#include <stdio.h>
#include "ArrowPad.h"

static int failures = 0;

typedef struct { double dx, dy; int want; } Step;

static void swipe(const char *name, const Step *steps, int count) {
    int axis = ArrowPadAxisFree, direction = ArrowPadNone;
    for (int i = 0; i < count; i++) {
        direction = arrow_pad_direction(direction, &axis, steps[i].dx, steps[i].dy);
        if (direction != steps[i].want) {
            printf("FAIL %s, step %d (%g, %g): direction %d, want %d\n", name, i, steps[i].dx, steps[i].dy, direction, steps[i].want);
            failures++;
        }
    }
}
#define SWIPE(name, ...) do { \
    const Step steps[] = {__VA_ARGS__}; \
    swipe(name, steps, sizeof(steps) / sizeof(steps[0])); \
} while (0)

int main(void) {
    SWIPE("a still finger", {0, 0, ArrowPadNone}, {5, 8, ArrowPadNone}, {0, 19, ArrowPadNone});
    SWIPE("up", {0, -21, ArrowPadUp});
    SWIPE("down", {3, 21, ArrowPadDown});
    SWIPE("left", {-21, 4, ArrowPadLeft});
    SWIPE("right", {30, -10, ArrowPadRight});
    SWIPE("down with sideways drift", {2, 25, ArrowPadDown}, {30, 28, ArrowPadDown}, {60, 25, ArrowPadDown}, {60, 5, ArrowPadNone});
    SWIPE("right with drift", {25, 2, ArrowPadRight}, {30, 40, ArrowPadRight});
    SWIPE("a diagonal waits for a clear direction", {20, 20, ArrowPadNone}, {22, 34, ArrowPadDown});
    SWIPE("down, then straight back up", {0, 30, ArrowPadDown}, {0, 5, ArrowPadNone}, {0, -25, ArrowPadUp});
    SWIPE("down, back to the middle, then right", {0, 30, ArrowPadDown}, {2, 5, ArrowPadNone}, {25, 3, ArrowPadRight});
    SWIPE("no flicker at the edge", {0, 21, ArrowPadDown}, {0, 18, ArrowPadDown}, {0, 13, ArrowPadDown}, {0, 11, ArrowPadNone}, {0, 15, ArrowPadNone});
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("arrow_pad_test: all passed\n");
    return 0;
}
