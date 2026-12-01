//
//  TerminalGeometry.h
//
//  The grid size xterm.js's fit addon picks for a view, from font metrics,
//  so the native side can give the guest a window size before the web view
//  has loaded. Plain C so it can be tested off device (tests/terminal).
//

#ifndef TERMINAL_GEOMETRY_H
#define TERMINAL_GEOMETRY_H

#include <math.h>
#include <stdbool.h>

// charWidth is the advance of "W" and charHeight the font's ascent plus
// descent, both in points at the terminal's font size; scale is the screen
// scale. Mirrors xterm.js: device pixels are floored for width and ceiled
// for height, and the fit addon floors the view size and the cell count.
static inline bool terminal_grid_size(double viewWidth, double viewHeight, double charWidth, double charHeight,
                                      double scale, int *cols, int *rows) {
    if (!(viewWidth > 0) || !(viewHeight > 0) || !(charWidth > 0) || !(charHeight > 0) || !(scale > 0))
        return false;
    double deviceWidth = floor(charWidth * scale);
    double deviceHeight = ceil(charHeight * scale);
    if (deviceWidth < 1 || deviceHeight < 1)
        return false;
    double cellWidth = deviceWidth / scale;
    double cellHeight = deviceHeight / scale;
    int c = (int) floor(floor(viewWidth) / cellWidth);
    int r = (int) floor(floor(viewHeight) / cellHeight);
    *cols = c < 2 ? 2 : c;
    *rows = r < 1 ? 1 : r;
    return true;
}

// One frame of scroll momentum, decelerating like UIScrollView's normal
// rate (0.998 per millisecond). Returns the distance to scroll for a frame of
// dt seconds and updates *velocity (points per second); *velocity becomes 0
// when it drops below the stop speed.
static inline double terminal_momentum_step(double *velocity, double dt) {
    const double rate = 0.998;
    const double stopSpeed = 30;
    if (!(dt > 0) || !(fabs(*velocity) >= stopSpeed)) {
        *velocity = 0;
        return 0;
    }
    if (dt > 0.1)
        dt = 0.1;
    double decay = pow(rate, dt * 1000);
    // Distance covered while the speed decays exponentially over the frame.
    double distance = *velocity * (decay - 1) / log(decay) * dt;
    *velocity *= decay;
    if (fabs(*velocity) < stopSpeed)
        *velocity = 0;
    return distance;
}

#endif
