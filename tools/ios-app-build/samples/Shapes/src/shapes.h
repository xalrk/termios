// C interface to the C++ part of the sample.
#ifndef SHAPES_H
#define SHAPES_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif
// Writes a one-line report into out and returns 0 when every check passed.
int shapes_report(char *out, size_t size);
#ifdef __cplusplus
}
#endif

#endif
