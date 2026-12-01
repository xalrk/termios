#include "Marker.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

static FILE *open_marker(const char *mode) {
    const char *home = getenv("HOME");
    if (!home)
        return 0;
    char path[1024];
    snprintf(path, sizeof path, "%s/Documents/launch.txt", home);
    return fopen(path, mode);
}

void marker_start(void) {
    FILE *file = open_marker("w");
    if (file)
        fclose(file);
}

void marker_add(const char *format, ...) {
    char line[512];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    FILE *file = open_marker("a");
    if (!file)
        return;
    fputs(line, file);
    fputs("\n", file);
    fclose(file);
}
