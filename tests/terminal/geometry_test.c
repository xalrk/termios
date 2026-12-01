// Tests for app/TerminalGeometry.h. Build and run with tests/terminal/run.sh.

#include <math.h>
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
    // Momentum: decays, keeps direction, stops, and covers about v / k
    // (k = -ln 0.998 * 1000) in total.
    double velocity = 2000, total = 0;
    int frames = 0;
    while (velocity != 0 && frames < 10000) {
        double step = terminal_momentum_step(&velocity, 1.0 / 60);
        if (step <= 0) {
            printf("FAIL momentum step not forward: %f\n", step);
            failures++;
            break;
        }
        total += step;
        frames++;
    }
    double expected = (2000 - 30) / (-log(0.998) * 1000);
    if (frames >= 10000 || fabs(total - expected) > expected * 0.05) {
        printf("FAIL momentum total %f after %d frames, expected about %f\n", total, frames, expected);
        failures++;
    }
    velocity = -500;
    if (terminal_momentum_step(&velocity, 1.0 / 60) >= 0 || velocity >= 0 || velocity < -500) {
        printf("FAIL momentum upward\n");
        failures++;
    }
    velocity = 10;
    if (terminal_momentum_step(&velocity, 1.0 / 60) != 0 || velocity != 0) {
        printf("FAIL momentum stop speed\n");
        failures++;
    }
    velocity = 1000;
    if (terminal_momentum_step(&velocity, 0) != 0 || velocity != 0) {
        printf("FAIL momentum zero time\n");
        failures++;
    }

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("geometry_test: all passed\n");
    return 0;
}
