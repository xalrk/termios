/*
 * ios-app-build mini-SDK: hand-written declarations.
 *
 * Every declaration in sdk/include was written for this project from public
 * API names and documented constant values. No file or text from Apple's SDK
 * is included. Only what the samples use is declared; see
 * docs/BUILDING_IOS_APPS.md for how to add an API.
 *
 * This header holds the scalar and geometry types shared by the other headers.
 * Layouts match the arm64 iOS ABI (LP64, CGFloat is double, BOOL is bool).
 */
#ifndef MINISDK_TYPES_H
#define MINISDK_TYPES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#define MINISDK_EXTERN_C extern "C"
#define MINISDK_BEGIN_C extern "C" {
#define MINISDK_END_C }
#else
#define MINISDK_EXTERN_C extern
#define MINISDK_BEGIN_C
#define MINISDK_END_C
#endif

#ifdef __OBJC__
#ifdef __cplusplus
typedef bool BOOL;
#else
typedef _Bool BOOL;
#endif
#define YES ((BOOL)1)
#define NO ((BOOL)0)
#ifndef nil
#define nil ((id)0)
#endif
#endif

typedef long NSInteger;
typedef unsigned long NSUInteger;
typedef double CGFloat;

typedef struct CGPoint { CGFloat x, y; } CGPoint;
typedef struct CGSize { CGFloat width, height; } CGSize;
typedef struct CGRect { CGPoint origin; CGSize size; } CGRect;

static inline CGPoint CGPointMake(CGFloat x, CGFloat y) {
    CGPoint p = {x, y};
    return p;
}

static inline CGSize CGSizeMake(CGFloat w, CGFloat h) {
    CGSize s = {w, h};
    return s;
}

static inline CGRect CGRectMake(CGFloat x, CGFloat y, CGFloat w, CGFloat h) {
    CGRect r = {{x, y}, {w, h}};
    return r;
}

#endif
