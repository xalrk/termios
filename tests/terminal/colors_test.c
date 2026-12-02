// Contrast and colour checks for the default themes, the phosphor themes and
// the accents in app/TerminalColors.h. Prints the contrast table quoted in
// docs/manual/getting-started.md and fails when a colour drops below its
// threshold. Build and run with tests/terminal/run.sh.
//
// Colour-vision deficiencies are simulated with the Machado, Oliveira and
// Fernandes (2009) matrices at full severity, applied in linear RGB; the
// distance is CIE76 delta E in CIELAB (D65).

#include <stdio.h>
#include <string.h>
#include "TerminalColors.h"

static int failures = 0;

static void check(bool ok, const char *what) {
    if (!ok) {
        printf("FAIL %s\n", what);
        failures++;
    }
}

static const char *const slot_names[16] = {
    "black", "red", "green", "yellow", "blue", "magenta", "cyan", "white",
    "bright black", "bright red", "bright green", "bright yellow",
    "bright blue", "bright magenta", "bright cyan", "bright white",
};

static void check_palette(const char *name, const char *const palette[16], const double minimum[16],
                          const char *background) {
    printf("%s on %s\n", name, background);
    printf("| Slot | Colour | Contrast | Minimum |\n|---|---|---|---|\n");
    for (int i = 0; i < 16; i++) {
        double ratio = terminal_color_contrast(palette[i], background);
        char minimum_text[16] = "-";
        if (minimum[i] > 0)
            snprintf(minimum_text, sizeof(minimum_text), "%.1f", minimum[i]);
        printf("| %d %s | `%s` | %.2f | %s |\n", i, slot_names[i], palette[i], ratio, minimum_text);
        char what[96];
        snprintf(what, sizeof(what), "%s slot %d (%s) %.2f below %.1f", name, i, palette[i], ratio, minimum[i]);
        check(ratio >= minimum[i], what);
    }
}

// Colour-vision simulation and CIELAB distance.

static const double cvd_matrices[3][3][3] = {
    {{0.152286, 1.052583, -0.204868}, {0.114503, 0.786281, 0.099216}, {-0.003882, -0.048116, 1.051998}},
    {{0.367322, 0.860646, -0.227968}, {0.280085, 0.672501, 0.047413}, {-0.011820, 0.042940, 0.968881}},
    {{1.255528, -0.076749, -0.178779}, {-0.078411, 0.930809, 0.147602}, {0.004733, 0.691367, 0.303900}},
};
static const char *const cvd_names[4] = {"protan", "deutan", "tritan", "typical"};

static double lab_f(double t) {
    return t > 0.008856 ? cbrt(t) : 7.787 * t + 16.0 / 116;
}

static void to_lab(const char *hex, int vision, double lab[3]) {
    int rgb[3];
    terminal_color_parse(hex, rgb);
    double linear[3], seen[3];
    for (int i = 0; i < 3; i++)
        linear[i] = terminal_channel_linear(rgb[i]);
    for (int i = 0; i < 3; i++) {
        if (vision == 3) {
            seen[i] = linear[i];
            continue;
        }
        double v = 0;
        for (int j = 0; j < 3; j++)
            v += cvd_matrices[vision][i][j] * linear[j];
        seen[i] = v < 0 ? 0 : v > 1 ? 1 : v;
    }
    double x = 0.4124 * seen[0] + 0.3576 * seen[1] + 0.1805 * seen[2];
    double y = 0.2126 * seen[0] + 0.7152 * seen[1] + 0.0722 * seen[2];
    double z = 0.0193 * seen[0] + 0.1192 * seen[1] + 0.9505 * seen[2];
    double fx = lab_f(x / 0.95047), fy = lab_f(y), fz = lab_f(z / 1.08883);
    lab[0] = 116 * fy - 16;
    lab[1] = 500 * (fx - fy);
    lab[2] = 200 * (fy - fz);
}

static double delta_e(const char *a, const char *b, int vision) {
    double la[3], lb[3];
    to_lab(a, vision, la);
    to_lab(b, vision, lb);
    return sqrt((la[0] - lb[0]) * (la[0] - lb[0]) + (la[1] - lb[1]) * (la[1] - lb[1]) +
                (la[2] - lb[2]) * (la[2] - lb[2]));
}

// Hue pairs that programs rely on telling apart, in normal and bright.
static void check_distinct(const char *name, const char *const palette[16]) {
    static const int pairs[][2] = {{2, 6}, {4, 5}, {1, 2}, {1, 3}, {4, 6}, {1, 5}, {2, 3}};
    // Protanopia and deuteranopia are the common deficiencies; tritanopia is
    // rare and gets a lower bar.
    static const double minimum[4] = {10, 10, 8, 15};
    printf("%s: delta E between slots (protan, deutan, tritan, typical)\n", name);
    for (size_t p = 0; p < sizeof(pairs) / sizeof(pairs[0]); p++) {
        for (int bright = 0; bright < 2; bright++) {
            int a = pairs[p][0] + 8 * bright, b = pairs[p][1] + 8 * bright;
            printf("  %-14s / %-14s", slot_names[a], slot_names[b]);
            for (int v = 0; v < 4; v++) {
                double d = delta_e(palette[a], palette[b], v);
                printf(" %5.1f", d);
                char what[128];
                snprintf(what, sizeof(what), "%s %s and %s too close for %s vision (%.1f)", name,
                         slot_names[a], slot_names[b], cvd_names[v], d);
                check(d >= minimum[v], what);
            }
            printf("\n");
        }
    }
}

static void check_accents(const char *name, const char *background, const char *foreground) {
    printf("Accents on %s (%s)\n", name, background);
    for (int i = 0; i < TERMINAL_ACCENT_COUNT; i++) {
        const char *color = terminal_accent_color(i, background, foreground);
        char selection[10], fill[8];
        terminal_selection_color(i, background, foreground, selection);
        terminal_color_blend(color, background, terminal_accents[i].fill_alpha, fill);
        double ratio = terminal_color_contrast(color, background);
        double text = terminal_color_contrast(foreground, fill);
        double visible = terminal_color_contrast(fill, background);
        printf("  %-10s %s %5.2f  selection %s: text %5.2f, fill against background %4.2f%s\n",
               terminal_accents[i].name, color, ratio, selection, text, visible,
               terminal_accents[i].base && strcmp(color, terminal_accents[i].base) != 0 ? "  (variant)" : "");
        char what[128];
        snprintf(what, sizeof(what), "accent %s on %s %.2f below 3", terminal_accents[i].name, name, ratio);
        check(ratio >= TERMINAL_ACCENT_MIN_CONTRAST, what);
        snprintf(what, sizeof(what), "text on the %s selection on %s %.2f below 4.5", terminal_accents[i].name, name, text);
        check(text >= 4.5, what);
        snprintf(what, sizeof(what), "the %s selection on %s barely visible (%.2f)", terminal_accents[i].name, name, visible);
        check(visible >= 1.4, what);
        // A selected key filled with the accent: its label colour.
        const char *ink = terminal_ink_on(color);
        snprintf(what, sizeof(what), "label on a %s key on %s below 3", terminal_accents[i].name, name);
        check(terminal_color_contrast(ink, color) >= 3, what);
    }
}

static void check_rules(void) {
    // Accent names.
    check(terminal_accent_parse("monochrome") == TERMINAL_ACCENT_MONOCHROME, "parse monochrome");
    check(terminal_accent_parse("verdigris") == TERMINAL_ACCENT_VERDIGRIS, "parse verdigris");
    check(terminal_accent_parse("sodium") == TERMINAL_ACCENT_SODIUM, "parse sodium");
    check(terminal_accent_parse("cyanotype") == TERMINAL_ACCENT_CYANOTYPE, "parse cyanotype");
    check(terminal_accent_parse("plum") == TERMINAL_ACCENT_PLUM, "parse plum");
    check(terminal_accent_parse("Plum") == -1, "names are lower case");
    check(terminal_accent_parse("") == -1 && terminal_accent_parse(NULL) == -1, "empty name rejected");
    check(terminal_accent_parse("#ff0000") == -1, "a colour is not an accent name");
    check(TERMINAL_ACCENT_DEFAULT == TERMINAL_ACCENT_MONOCHROME, "default accent is monochrome");

    // Per-background variants on the default backgrounds: only sodium on the
    // light paper needs one.
    check(!strcmp(terminal_accent_color(TERMINAL_ACCENT_SODIUM, TERMINAL_LIGHT_BACKGROUND, TERMINAL_LIGHT_FOREGROUND), "#a47708"),
          "sodium on light uses its darker version");
    check(!strcmp(terminal_accent_color(TERMINAL_ACCENT_SODIUM, TERMINAL_DARK_BACKGROUND, TERMINAL_DARK_FOREGROUND), "#b8860b"),
          "sodium on dark is the brand colour");
    check(!strcmp(terminal_accent_color(TERMINAL_ACCENT_VERDIGRIS, TERMINAL_LIGHT_BACKGROUND, TERMINAL_LIGHT_FOREGROUND), "#3e8f7f"),
          "verdigris on light is the brand colour");
    check(!strcmp(terminal_accent_color(TERMINAL_ACCENT_MONOCHROME, TERMINAL_DARK_BACKGROUND, TERMINAL_DARK_FOREGROUND), TERMINAL_DARK_FOREGROUND),
          "monochrome is the foreground ink");
    // Other backgrounds: a lighter version on black, a darker one on white,
    // the foreground when neither reaches 3:1 on a mid grey.
    check(!strcmp(terminal_accent_color(TERMINAL_ACCENT_PLUM, "#000000", "#ffffff"), "#a0608f"), "plum on black");
    check(!strcmp(terminal_accent_color(TERMINAL_ACCENT_SODIUM, "#ffffff", "#000000"), "#b8860b"), "sodium on white is 3.1:1 and stays");
    check(!strcmp(terminal_accent_color(TERMINAL_ACCENT_SODIUM, "#f4f4f4", "#000000"), "#a47708"), "sodium on a light grey");
    check(!strcmp(terminal_accent_color(TERMINAL_ACCENT_CYANOTYPE, "#1e3050", "#ffffff"), "#86abdb"), "cyanotype on navy");
    check(!strcmp(terminal_accent_color(TERMINAL_ACCENT_VERDIGRIS, "#6a7a76", "#000000"), "#000000"), "verdigris on grey falls back");
    check(!strcmp(terminal_accent_color(99, "#000000", "#ffffff"), "#ffffff"), "an unknown accent is monochrome");
    char selection[10];
    terminal_selection_color(TERMINAL_ACCENT_VERDIGRIS, TERMINAL_DARK_BACKGROUND, TERMINAL_DARK_FOREGROUND, selection);
    check(!strcmp(selection, "#3e8f7f59"), "selection colour carries the alpha");

    // Colour parsing.
    int rgb[3];
    check(terminal_color_parse("#abc", rgb) && rgb[0] == 0xaa && rgb[2] == 0xcc, "parse #rgb");
    check(terminal_color_parse("#12141aff", rgb) && rgb[0] == 0x12 && rgb[2] == 0x1a, "parse #rrggbbaa");
    check(!terminal_color_parse("12141a", rgb) && !terminal_color_parse("#12141g", rgb) && !terminal_color_parse("#12345", rgb),
          "reject malformed colours");
    check(fabs(terminal_color_contrast("#000000", "#ffffff") - 21) < 0.01, "black on white is 21:1");

    // Theme selection: a new install, an install that never picked a theme
    // (earlier versions stored "xterm" at every launch), and kept choices.
    check(!strcmp(terminal_theme_effective_name(NULL, false), "Termios"), "new install gets Termios");
    check(!strcmp(terminal_theme_effective_name("xterm", false), "Termios"), "unpicked xterm moves to Termios");
    check(!strcmp(terminal_theme_effective_name("xterm", true), "xterm"), "picked xterm stays");
    check(!strcmp(terminal_theme_effective_name("dracula", false), "dracula"), "another stored theme stays");
    check(!strcmp(terminal_theme_effective_name("Termios Light", true), "Termios Light"), "picked Termios Light stays");
    check(!strcmp(terminal_theme_effective_name("", true), "Termios"), "an empty name gets Termios");

    // Light or dark: Termios follows the system unless the Color Scheme
    // setting picks one; Termios Dark and Termios Light (and the older
    // always-dark themes) ignore both.
    check(terminal_colors_use_dark(0, true, false, false), "Termios, system dark: dark");
    check(!terminal_colors_use_dark(0, false, false, false), "Termios, system switches to light: light");
    check(terminal_colors_use_dark(2, false, false, false), "Termios, scheme dark on a light system: dark");
    check(!terminal_colors_use_dark(1, true, false, false), "Termios, scheme light on a dark system: light");
    check(terminal_colors_use_dark(0, false, true, false) && terminal_colors_use_dark(1, true, true, false),
          "Termios Dark is always dark");
    check(!terminal_colors_use_dark(0, true, false, true) && !terminal_colors_use_dark(2, false, false, true),
          "Termios Light is always light");
}

int main(void) {
    check_palette("Termios Dark", terminal_dark_palette, terminal_dark_minimum, TERMINAL_DARK_BACKGROUND);
    printf("foreground %s: %.2f\n\n", TERMINAL_DARK_FOREGROUND,
           terminal_color_contrast(TERMINAL_DARK_FOREGROUND, TERMINAL_DARK_BACKGROUND));
    check_palette("Termios Light", terminal_light_palette, terminal_light_minimum, TERMINAL_LIGHT_BACKGROUND);
    printf("foreground %s: %.2f\n\n", TERMINAL_LIGHT_FOREGROUND,
           terminal_color_contrast(TERMINAL_LIGHT_FOREGROUND, TERMINAL_LIGHT_BACKGROUND));
    check(terminal_color_contrast(TERMINAL_DARK_FOREGROUND, TERMINAL_DARK_BACKGROUND) >= 7, "dark foreground");
    check(terminal_color_contrast(TERMINAL_LIGHT_FOREGROUND, TERMINAL_LIGHT_BACKGROUND) >= 7, "light foreground");
    check_distinct("Termios Dark", terminal_dark_palette);
    check_distinct("Termios Light", terminal_light_palette);
    printf("\n");
    // The phosphor looks are dark themes: the same minimums apply.
    check_palette(TERMINAL_PHOSPHOR_GREEN, terminal_phosphor_green_palette, terminal_dark_minimum,
                  TERMINAL_PHOSPHOR_GREEN_BACKGROUND);
    check(terminal_color_contrast(TERMINAL_PHOSPHOR_GREEN_FOREGROUND, TERMINAL_PHOSPHOR_GREEN_BACKGROUND) >= 7,
          "phosphor-green foreground");
    check_distinct(TERMINAL_PHOSPHOR_GREEN, terminal_phosphor_green_palette);
    check_palette(TERMINAL_PHOSPHOR_AMBER, terminal_phosphor_amber_palette, terminal_dark_minimum,
                  TERMINAL_PHOSPHOR_AMBER_BACKGROUND);
    check(terminal_color_contrast(TERMINAL_PHOSPHOR_AMBER_FOREGROUND, TERMINAL_PHOSPHOR_AMBER_BACKGROUND) >= 7,
          "phosphor-amber foreground");
    check_distinct(TERMINAL_PHOSPHOR_AMBER, terminal_phosphor_amber_palette);
    printf("\n");
    check_accents("Termios Dark", TERMINAL_DARK_BACKGROUND, TERMINAL_DARK_FOREGROUND);
    check_accents("Termios Light", TERMINAL_LIGHT_BACKGROUND, TERMINAL_LIGHT_FOREGROUND);
    check_accents(TERMINAL_PHOSPHOR_GREEN, TERMINAL_PHOSPHOR_GREEN_BACKGROUND, TERMINAL_PHOSPHOR_GREEN_FOREGROUND);
    check_accents(TERMINAL_PHOSPHOR_AMBER, TERMINAL_PHOSPHOR_AMBER_BACKGROUND, TERMINAL_PHOSPHOR_AMBER_FOREGROUND);
    check_rules();
    if (failures) {
        printf("%d colour checks failed\n", failures);
        return 1;
    }
    printf("colour checks passed\n");
    return 0;
}
