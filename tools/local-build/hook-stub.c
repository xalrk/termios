// Stand-in for app/hook.c in builds without MiG, which generates the
// mach_exc server that hook.c needs. hook() installs nothing and reports
// success (app/AccessibilityFixes.m asserts on failure), so the VoiceOver
// workaround in that file is not applied in such builds.
#include <stddef.h>
#include "hook.h"

void *find_symbol(void *base, char *symbol) {
    (void)base;
    (void)symbol;
    return NULL;
}

bool hook(void *old, void *new) {
    (void)old;
    (void)new;
    return true;
}
