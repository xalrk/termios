/*
 * ios-app-build mini-SDK: hand-written declarations.
 *
 * Every declaration in sdk/include was written for this project from public
 * API names, signatures and documented constant values. No file or text from
 * Apple's SDK is included. Only what the samples use is declared; see
 * docs/BUILDING_IOS_APPS.md for how declarations are derived and reviewed.
 *
 * Annotations read by the compiler and by lib/sdk_check.py:
 *   MINISDK_CLASS(LIB, VERSION)  before an @interface: the library that
 *                                exports the class and the iOS version that
 *                                introduced it.
 *   MINISDK_FUNC(LIB, VERSION)   before a C function declaration.
 *   MINISDK_DATA(LIB, VERSION)   before an extern variable or constant.
 *   MINISDK_IOS(VERSION)         after a method or enumerator introduced in a
 *                                later iOS version than its class.
 * LIB is libSystem, libobjc, libc++ or a framework name; it names the stub
 * (.tbd) that must list the symbol. With ios-app-build's
 * -Werror=unguarded-availability, using a declaration newer than the app's
 * MIN_IOS is a build error unless the code checks @available first.
 *
 * Layouts match the arm64 iOS ABI (LP64, CGFloat is double, BOOL is bool).
 */
#ifndef MINISDK_TYPES_H
#define MINISDK_TYPES_H

#include <stddef.h>
#include <stdint.h>

#define MINISDK_IOS(version) __attribute__((availability(ios, introduced = version)))
#define MINISDK_CLASS(lib, version) MINISDK_IOS(version)
#define MINISDK_FUNC(lib, version) MINISDK_IOS(version)
#define MINISDK_DATA(lib, version) MINISDK_IOS(version)

#ifdef __cplusplus
#define MINISDK_BEGIN_C extern "C" {
#define MINISDK_END_C }
#else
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
#ifdef __cplusplus
#define nil __null
#else
#define nil ((void *)0)
#endif
#endif
#endif

typedef long NSInteger;
typedef unsigned long NSUInteger;
typedef double CGFloat;
typedef double NSTimeInterval;
typedef double CFTimeInterval;

typedef struct CGPoint { CGFloat x, y; } CGPoint;
typedef struct CGSize { CGFloat width, height; } CGSize;
typedef struct CGRect { CGPoint origin; CGSize size; } CGRect;
typedef struct UIEdgeInsets { CGFloat top, left, bottom, right; } UIEdgeInsets;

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

static inline UIEdgeInsets UIEdgeInsetsMake(CGFloat top, CGFloat left, CGFloat bottom, CGFloat right) {
    UIEdgeInsets i = {top, left, bottom, right};
    return i;
}

#endif
