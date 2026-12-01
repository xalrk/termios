// Tests for app/TerminalGeometry.h. Build and run with tests/terminal/run.sh.

#include <stdio.h>
#include "TerminalGeometry.h"

static int failures = 0;

static void expect(const char *name, double w, double h, double cw, double ch, double scale, int wantCols, int wantRows) {
    int cols = 0, rows = 0;
    bool ok = terminal_grid_size(w, h, cw, ch, scale, &cols, &rows);
    if (!ok || cols != wantCols || rows != wantRows) {
        printf("FAIL %s: got %s %dx%d want %dx%d\n", name, ok ? "ok" : "no size", cols, rows, wantCols, wantRows);
        failures++;
    }
}

static void expect_none(const char *name, double w, double h, double cw, double ch, double scale) {
    int cols = -1, rows = -1;
    if (terminal_grid_size(w, h, cw, ch, scale, &cols, &rows) || cols != -1 || rows != -1) {
        printf("FAIL %s: expected no size\n", name);
        failures++;
    }
}

int main(void) {
    // 12 pt JetBrains Mono: advance 7.2, ascent + descent 15.84 (1.02 + 0.3 em).
    // 3x: width floor(21.6) = 21 -> 7 pt, height ceil(47.52) = 48 -> 16 pt.
    expect("iphone portrait", 390, 600, 7.2, 15.84, 3, 55, 37);
    expect("iphone landscape", 844, 250, 7.2, 15.84, 3, 120, 15);
    // 2x: width floor(14.4) = 14 -> 7, height ceil(31.68) = 32 -> 16.
    expect("ipad", 1024, 700.9, 7.2, 15.84, 2, 146, 43);
    // 1x rounds the advance down to whole points.
    expect("1x", 100, 100, 7.9, 15.1, 1, 14, 6);
    // Minimums from the fit addon.
    expect("tiny", 5, 5, 7.2, 15.84, 3, 2, 1);
    expect_none("no view", 0, 600, 7.2, 15.84, 3);
    expect_none("no font", 390, 600, 0, 15.84, 3);
    expect_none("no scale", 390, 600, 7.2, 15.84, 0);
    expect_none("nan", 390, 600, 0.0 / 0.0, 15.84, 3);
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("geometry_test: all passed\n");
    return 0;
}
