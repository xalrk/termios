/*
 * ios-app-build mini-SDK: hand-written subset of the C library declarations
 * exported by libSystem on iOS. No text from Apple's SDK. Each function is
 * annotated with MINISDK_FUNC and listed in sdk/usr/lib/libSystem.tbd.
 */
#ifndef MINISDK_STDIO_H
#define MINISDK_STDIO_H

#include <minisdk/types.h>
#include <stdarg.h>

MINISDK_BEGIN_C
typedef struct minisdk_file FILE;

MINISDK_FUNC(libSystem, 2.0) FILE *fopen(const char *path, const char *mode);
MINISDK_FUNC(libSystem, 2.0) int fclose(FILE *file);
MINISDK_FUNC(libSystem, 2.0) int fputs(const char *text, FILE *file);
MINISDK_FUNC(libSystem, 2.0) int fprintf(FILE *file, const char *format, ...) __attribute__((format(printf, 2, 3)));
MINISDK_FUNC(libSystem, 2.0) int snprintf(char *buffer, size_t size, const char *format, ...) __attribute__((format(printf, 3, 4)));
MINISDK_FUNC(libSystem, 2.0) int vsnprintf(char *buffer, size_t size, const char *format, va_list args) __attribute__((format(printf, 3, 0)));
MINISDK_END_C

#endif
