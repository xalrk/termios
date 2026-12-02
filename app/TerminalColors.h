//
//  TerminalColors.h
//
//  The default themes, Termios Dark and Termios Light, the accent colours,
//  and the contrast rules behind them. Plain C, shared by Theme.m,
//  UserPreferences.m and the check in tests/terminal/colors_test.c, which
//  prints the contrast table in docs/manual/getting-started.md and fails when
//  a colour drops below its threshold.
//

#ifndef TERMINAL_COLORS_H
#define TERMINAL_COLORS_H

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

// Brand inks and the light paper.
#define TERMINAL_INK_DARK "#12141a"
#define TERMINAL_INK_LIGHT "#ebeef0"
#define TERMINAL_PAPER_LIGHT "#f0f0ec"

// Termios Dark: light ink on the dark ink.
#define TERMINAL_DARK_BACKGROUND TERMINAL_INK_DARK
#define TERMINAL_DARK_FOREGROUND TERMINAL_INK_LIGHT
// Termios Light: the dark ink on the light paper.
#define TERMINAL_LIGHT_BACKGROUND TERMINAL_PAPER_LIGHT
#define TERMINAL_LIGHT_FOREGROUND TERMINAL_INK_DARK

// The 16 ANSI colours, built from the brand hues: verdigris as green, sodium
// as yellow, cyanotype as blue, plum as magenta, with an iron-oxide red and a
// teal cyan of the same weight. Where a brand hue misses its threshold on a
// background, the slot holds a lighter (dark theme) or darker (light theme)
// version of the same hue. Black and bright white are the brand inks.
static const char *const terminal_dark_palette[16] = {
    "#12141a", // black: the dark ink
    "#cc6352", // red: iron oxide, lightened
    "#3e8f7f", // green: verdigris
    "#b8860b", // yellow: sodium
    "#5a86bd", // blue: cyanotype, lightened
    "#ab7099", // magenta: plum, lightened
    "#4fa6c0", // cyan: teal
    "#b3b9bf", // white: light grey
    "#6c747e", // bright black: mid grey
    "#e8907f", // bright red
    "#5cbfa9", // bright green
    "#e2b44a", // bright yellow
    "#86abdb", // bright blue
    "#cc98bf", // bright magenta
    "#85cde0", // bright cyan
    "#ebeef0", // bright white: the light ink
};

static const char *const terminal_light_palette[16] = {
    "#12141a", // black: the dark ink
    "#a8402f", // red: iron oxide, darkened
    "#255d52", // green: verdigris, darkened
    "#85610a", // yellow: sodium, darkened
    "#36598a", // blue: cyanotype, darkened
    "#8f5480", // magenta: plum, darkened
    "#2c748e", // cyan: teal, darkened
    "#7d838b", // white: mid grey
    "#5b6169", // bright black: dark grey
    "#c4543f", // bright red
    "#357d6f", // bright green: verdigris, a little darker
    "#a47708", // bright yellow: sodium, darker (sodium is 2.85:1 here)
    "#4a78b0", // bright blue: cyanotype
    "#a0608f", // bright magenta: plum
    "#3b91b0", // bright cyan
    "#ebeef0", // bright white: the light ink
};

// Minimum contrast of each slot against its theme's background; 0 means no
// minimum (black on the dark theme and bright white on the light theme are
// the background's own ink, as in other terminals).
static const double terminal_dark_minimum[16] = {
    0, 4.5, 4.5, 4.5, 4.5, 4.5, 4.5, 4.5,
    3.0, 4.5, 4.5, 4.5, 4.5, 4.5, 4.5, 4.5,
};
static const double terminal_light_minimum[16] = {
    4.5, 4.5, 4.5, 4.5, 4.5, 4.5, 4.5, 3.0,
    3.0, 3.0, 3.0, 3.0, 3.0, 3.0, 3.0, 0,
};

// Two classic looks offered beside the default: green and amber phosphor on
// black, after the monochrome terminals of the 1970s and 1980s. Every slot
// stays in the phosphor's hue family; the slots that programs pair (red and
// green, blue and cyan, ...) differ in lightness by at least 15 CIELAB units
// and in tint, so they stay apart for every kind of colour vision, and each
// meets the dark theme's minimum contrast (tests/terminal/colors_test.c).
#define TERMINAL_PHOSPHOR_GREEN "phosphor-green"
#define TERMINAL_PHOSPHOR_GREEN_BACKGROUND "#060d05"
#define TERMINAL_PHOSPHOR_GREEN_FOREGROUND "#3dff7a"
static const char *const terminal_phosphor_green_palette[16] = {
    "#0e150c", // black: near the background
    "#898b30", // red: olive
    "#80f073", // green: the phosphor
    "#99ba47", // yellow: yellow-green
    "#2f967c", // blue: teal
    "#90b799", // magenta: pale sage
    "#23c2b3", // cyan: mint
    "#bed1bb", // white: pale green
    "#5d6c5b", // bright black: dim green-grey
    "#a5a546", // bright red: bright olive
    "#d5ffcb", // bright green: almost white
    "#b4d65d", // bright yellow
    "#4eb196", // bright blue
    "#abd3b4", // bright magenta
    "#4ddecf", // bright cyan
    "#ecfaea", // bright white
};

#define TERMINAL_PHOSPHOR_AMBER "phosphor-amber"
#define TERMINAL_PHOSPHOR_AMBER_BACKGROUND "#110a02"
#define TERMINAL_PHOSPHOR_AMBER_FOREGROUND "#ffb000"
static const char *const terminal_phosphor_amber_palette[16] = {
    "#1a1208", // black: near the background
    "#d9633c", // red: orange-red
    "#ffd16e", // green: pale gold
    "#e89f27", // yellow: the amber itself
    "#ac7c59", // blue: brown
    "#e19e8c", // magenta: rose
    "#c1ae5a", // cyan: khaki
    "#e4c7a8", // white: pale amber
    "#786552", // bright black: dim brown-grey
    "#f87d54", // bright red
    "#fff2da", // bright green: almost white
    "#febe54", // bright yellow
    "#c89672", // bright blue: tan
    "#ffb9a6", // bright magenta: salmon
    "#dec974", // bright cyan: straw
    "#fff5eb", // bright white
};

// Built-in theme names. Until a theme was picked, earlier versions stored the
// old default, "xterm", at every launch.
#define TERMINAL_THEME_DEFAULT "Termios"
#define TERMINAL_THEME_DARK "Termios Dark"
#define TERMINAL_THEME_LIGHT "Termios Light"
#define TERMINAL_THEME_OLD_DEFAULT "xterm"

// Accents. Monochrome, the default, is the foreground ink of whatever is
// behind it. A hue whose base colour falls below
// TERMINAL_ACCENT_MIN_CONTRAST against a background uses its darker version
// on light backgrounds and its lighter version on dark ones; if that also
// falls short, the foreground ink.
enum {
    TERMINAL_ACCENT_MONOCHROME = 0,
    TERMINAL_ACCENT_VERDIGRIS,
    TERMINAL_ACCENT_SODIUM,
    TERMINAL_ACCENT_CYANOTYPE,
    TERMINAL_ACCENT_PLUM,
    TERMINAL_ACCENT_COUNT,
};
#define TERMINAL_ACCENT_DEFAULT TERMINAL_ACCENT_MONOCHROME
#define TERMINAL_ACCENT_MIN_CONTRAST 3.0

struct terminal_accent {
    const char *name;   // stored value, as in /proc/ish/defaults/accent
    const char *label;  // shown in Settings
    const char *base;   // NULL for monochrome
    const char *darker; // for light backgrounds
    const char *lighter; // for dark backgrounds
    double fill_alpha;  // selection and selected-tab fill
};

static const struct terminal_accent terminal_accents[TERMINAL_ACCENT_COUNT] = {
    {"monochrome", "Monochrome", NULL, NULL, NULL, 0.25},
    {"verdigris", "Verdigris", "#3e8f7f", "#357d6f", "#5cbfa9", 0.35},
    {"sodium", "Sodium", "#b8860b", "#a47708", "#e2b44a", 0.35},
    {"cyanotype", "Cyanotype", "#4a78b0", "#36598a", "#86abdb", 0.35},
    {"plum", "Plum", "#a0608f", "#8f5480", "#cc98bf", 0.35},
};

// The accent with this stored name, or -1.
static inline int terminal_accent_parse(const char *name) {
    if (name == NULL)
        return -1;
    for (int i = 0; i < TERMINAL_ACCENT_COUNT; i++) {
        if (strcmp(name, terminal_accents[i].name) == 0)
            return i;
    }
    return -1;
}

// "#rgb" or "#rrggbb" (an alpha suffix of "#rgba" or "#rrggbbaa" is
// ignored) into 0-255 channels.
static inline bool terminal_color_parse(const char *hex, int rgb[3]) {
    if (hex == NULL || hex[0] != '#')
        return false;
    size_t length = strlen(hex + 1);
    int digits[8] = {0};
    for (size_t i = 0; i < length && i < 8; i++) {
        char c = hex[1 + i];
        if (c >= '0' && c <= '9') digits[i] = c - '0';
        else if (c >= 'a' && c <= 'f') digits[i] = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') digits[i] = c - 'A' + 10;
        else return false;
    }
    if (length == 3 || length == 4) {
        for (int i = 0; i < 3; i++)
            rgb[i] = digits[i] * 17;
    } else if (length == 6 || length == 8) {
        for (int i = 0; i < 3; i++)
            rgb[i] = digits[2 * i] * 16 + digits[2 * i + 1];
    } else {
        return false;
    }
    return true;
}

static inline double terminal_channel_linear(int channel) {
    double c = channel / 255.0;
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

// WCAG 2 relative luminance, or -1 for an unreadable colour.
static inline double terminal_color_luminance(const char *hex) {
    int rgb[3];
    if (!terminal_color_parse(hex, rgb))
        return -1;
    return 0.2126 * terminal_channel_linear(rgb[0]) + 0.7152 * terminal_channel_linear(rgb[1]) +
        0.0722 * terminal_channel_linear(rgb[2]);
}

// WCAG 2 contrast ratio (1 to 21), or 0 if either colour is unreadable.
static inline double terminal_color_contrast(const char *a, const char *b) {
    double la = terminal_color_luminance(a), lb = terminal_color_luminance(b);
    if (la < 0 || lb < 0)
        return 0;
    if (la < lb) {
        double t = la;
        la = lb;
        lb = t;
    }
    return (la + 0.05) / (lb + 0.05);
}

// Whether text is darker than this background: the black ink reads better on
// it than white does.
static inline bool terminal_background_is_light(const char *background) {
    return terminal_color_contrast(background, "#000000") > terminal_color_contrast(background, "#ffffff");
}

// The accent colour to draw on `background`; `foreground` is the ink drawn
// there, used for monochrome and as the last resort.
static inline const char *terminal_accent_color(int accent, const char *background, const char *foreground) {
    if (accent < 0 || accent >= TERMINAL_ACCENT_COUNT)
        accent = TERMINAL_ACCENT_DEFAULT;
    const struct terminal_accent *info = &terminal_accents[accent];
    if (info->base == NULL)
        return foreground;
    if (terminal_color_contrast(info->base, background) >= TERMINAL_ACCENT_MIN_CONTRAST)
        return info->base;
    const char *variant = terminal_background_is_light(background) ? info->darker : info->lighter;
    if (terminal_color_contrast(variant, background) >= TERMINAL_ACCENT_MIN_CONTRAST)
        return variant;
    return foreground;
}

// The selection fill: the accent colour with the accent's fill alpha, as
// "#rrggbbaa" in `out` (at least 10 bytes). Text keeps its own colour on it.
static inline void terminal_selection_color(int accent, const char *background, const char *foreground, char out[10]) {
    if (accent < 0 || accent >= TERMINAL_ACCENT_COUNT)
        accent = TERMINAL_ACCENT_DEFAULT;
    int rgb[3] = {0, 0, 0};
    terminal_color_parse(terminal_accent_color(accent, background, foreground), rgb);
    int alpha = (int) lround(terminal_accents[accent].fill_alpha * 255);
    snprintf(out, 10, "#%02x%02x%02x%02x", rgb[0], rgb[1], rgb[2], alpha);
}

// `color` composited over `background` with `alpha`, as "#rrggbb" in `out`.
static inline void terminal_color_blend(const char *color, const char *background, double alpha, char out[8]) {
    int a[3] = {0, 0, 0}, b[3] = {0, 0, 0};
    terminal_color_parse(color, a);
    terminal_color_parse(background, b);
    snprintf(out, 8, "#%02x%02x%02x", (int) lround(a[0] * alpha + b[0] * (1 - alpha)),
             (int) lround(a[1] * alpha + b[1] * (1 - alpha)), (int) lround(a[2] * alpha + b[2] * (1 - alpha)));
}

// The brand ink that reads best on a filled accent (a selected key).
static inline const char *terminal_ink_on(const char *fill) {
    return terminal_color_contrast(fill, TERMINAL_INK_DARK) >= terminal_color_contrast(fill, TERMINAL_INK_LIGHT)
        ? TERMINAL_INK_DARK : TERMINAL_INK_LIGHT;
}

// The theme to use for the stored theme preference. Until a theme was picked
// (`chosen`), a stored "xterm" is the old default that earlier versions wrote
// at every launch, so it moves to the new default.
static inline const char *terminal_theme_effective_name(const char *stored, bool chosen) {
    if (stored == NULL || stored[0] == '\0')
        return TERMINAL_THEME_DEFAULT;
    if (!chosen && strcmp(stored, TERMINAL_THEME_OLD_DEFAULT) == 0)
        return TERMINAL_THEME_DEFAULT;
    return stored;
}

// Whether the dark palette and a dark interface apply. `scheme` is the Color
// Scheme setting (0 match system, 1 light, 2 dark); a theme's overrides win:
// `light_override` turns a light choice dark, `dark_override` a dark one
// light (Termios Dark and Termios Light set one each; Termios sets neither).
static inline bool terminal_colors_use_dark(int scheme, bool system_dark, bool light_override, bool dark_override) {
    bool dark = scheme == 2 ? true : scheme == 1 ? false : system_dark;
    return dark ? !dark_override : light_override;
}

#endif
