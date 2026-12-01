/*
 * ios-app-build mini-SDK: hand-written subset of the C library declarations
 * exported by libSystem on iOS. No text from Apple's SDK. Add a function here
 * and its symbol to sdk/usr/lib/libSystem.tbd before using it.
 */
#ifndef MINISDK_STDIO_H
#define MINISDK_STDIO_H

#include <minisdk/types.h>
#include <stdarg.h>

MINISDK_BEGIN_C
typedef struct minisdk_file FILE;

FILE *fopen(const char *path, const char *mode);
int fclose(FILE *file);
int fputs(const char *text, FILE *file);
int fprintf(FILE *file, const char *format, ...) __attribute__((format(printf, 2, 3)));
int snprintf(char *buffer, size_t size, const char *format, ...) __attribute__((format(printf, 3, 4)));
int vsnprintf(char *buffer, size_t size, const char *format, va_list args) __attribute__((format(printf, 3, 0)));
MINISDK_END_C

#endif
