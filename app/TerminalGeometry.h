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

#endif
