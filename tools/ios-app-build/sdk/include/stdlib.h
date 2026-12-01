/*
 * ios-app-build mini-SDK: hand-written subset of the C library declarations
 * exported by libSystem on iOS. No text from Apple's SDK.
 */
#ifndef MINISDK_STDLIB_H
#define MINISDK_STDLIB_H

#include <minisdk/types.h>

MINISDK_BEGIN_C
MINISDK_FUNC(libSystem, 2.0) char *getenv(const char *name);
MINISDK_FUNC(libSystem, 2.0) void *malloc(size_t size);
MINISDK_FUNC(libSystem, 2.0) void *calloc(size_t count, size_t size);
MINISDK_FUNC(libSystem, 2.0) void *realloc(void *pointer, size_t size);
MINISDK_FUNC(libSystem, 2.0) void free(void *pointer);
MINISDK_FUNC(libSystem, 2.0) void abort(void) __attribute__((noreturn));
MINISDK_FUNC(libSystem, 2.0) void exit(int status) __attribute__((noreturn));
MINISDK_END_C

#endif
