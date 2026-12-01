/*
 * ios-app-build mini-SDK: hand-written subset of the C library declarations
 * exported by libSystem on iOS. No text from Apple's SDK.
 */
#ifndef MINISDK_STDLIB_H
#define MINISDK_STDLIB_H

#include <minisdk/types.h>

MINISDK_BEGIN_C
char *getenv(const char *name);
void *malloc(size_t size);
void *calloc(size_t count, size_t size);
void *realloc(void *pointer, size_t size);
void free(void *pointer);
void abort(void) __attribute__((noreturn));
void exit(int status) __attribute__((noreturn));
MINISDK_END_C

#endif
