//
//  ArrowPad.h
//
//  Which arrow the key bar's arrow pad sends for a finger that has moved
//  from where it touched down. Shared by ArrowBarButton and the check in
//  tests/terminal.
//

#ifndef ARROW_PAD_H
#define ARROW_PAD_H

#include <math.h>

// The values of ArrowDirection.
enum { ArrowPadNone, ArrowPadUp, ArrowPadDown, ArrowPadLeft, ArrowPadRight };
enum { ArrowPadAxisFree, ArrowPadAxisVertical, ArrowPadAxisHorizontal };

#define ARROW_PAD_START 20.0 // points before the first arrow
#define ARROW_PAD_STOP 12.0  // points under which an arrow stops
#define ARROW_PAD_CLEAR 1.5  // how much further along one axis than the other

// The first clear direction fixes the axis, so a finger that moves down and
// drifts sideways sends no Left or Right, which would change a setting in a
// menu. Coming back to the middle frees the axis again. `axis` starts at
// ArrowPadAxisFree for each touch.
static inline int arrow_pad_direction(int current, int *axis, double dx, double dy) {
    double x = fabs(dx), y = fabs(dy);
    if (hypot(dx, dy) < ARROW_PAD_STOP) {
        *axis = ArrowPadAxisFree;
        return ArrowPadNone;
    }
    if (*axis == ArrowPadAxisFree) {
        if (hypot(dx, dy) < ARROW_PAD_START)
            return ArrowPadNone;
        if (y >= x * ARROW_PAD_CLEAR)
            *axis = ArrowPadAxisVertical;
        else if (x >= y * ARROW_PAD_CLEAR)
            *axis = ArrowPadAxisHorizontal;
        else
            return ArrowPadNone;
    }
    double along = *axis == ArrowPadAxisVertical ? dy : dx;
    int direction = *axis == ArrowPadAxisVertical ? (dy > 0 ? ArrowPadDown : ArrowPadUp)
                                                  : (dx > 0 ? ArrowPadRight : ArrowPadLeft);
    double needed = direction == current ? ARROW_PAD_STOP : ARROW_PAD_START;
    return fabs(along) >= needed ? direction : ArrowPadNone;
}

#endif
