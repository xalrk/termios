/*
 * ios-app-build mini-SDK: hand-written subset of the C library declarations
 * exported by libSystem on iOS. No text from Apple's SDK.
 */
#ifndef MINISDK_STRING_H
#define MINISDK_STRING_H

#include <minisdk/types.h>

MINISDK_BEGIN_C
MINISDK_FUNC(libSystem, 2.0) size_t strlen(const char *text);
MINISDK_FUNC(libSystem, 2.0) int strcmp(const char *a, const char *b);
MINISDK_FUNC(libSystem, 2.0) void *memcpy(void *destination, const void *source, size_t size);
MINISDK_FUNC(libSystem, 2.0) void *memmove(void *destination, const void *source, size_t size);
MINISDK_FUNC(libSystem, 2.0) void *memset(void *destination, int value, size_t size);
MINISDK_END_C

#endif
