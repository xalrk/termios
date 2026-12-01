/*
 * ios-app-build mini-SDK: hand-written declarations for a subset of Foundation
 * and the Objective-C root class. Written from public API names; no text from
 * Apple's SDK. Each class declared here must also be listed in the matching
 * .tbd stub (objc-classes) when code refers to the class itself.
 */
#ifndef MINISDK_FOUNDATION_H
#define MINISDK_FOUNDATION_H

#include <minisdk/types.h>

/* Implemented by libobjc (sdk/usr/lib/libobjc.tbd). */
__attribute__((objc_root_class))
@interface NSObject {
    Class isa;
}
+ (instancetype)alloc;
+ (instancetype)new;
+ (Class)class;
- (instancetype)init;
- (Class)class;
@end

/* Foundation.tbd */
@interface NSString : NSObject
+ (instancetype)stringWithFormat:(NSString *)format, ...;
+ (instancetype)stringWithUTF8String:(const char *)bytes;
- (const char *)UTF8String;
- (NSUInteger)length;
@end

/* CoreFoundation.tbd: on current iOS the collection classes live there. */
@interface NSArray : NSObject
+ (instancetype)arrayWithObjects:(const id[])objects count:(NSUInteger)count;
- (NSUInteger)count;
- (id)objectAtIndexedSubscript:(NSUInteger)index;
@end

/* Used only as a type; no stub entry. */
@interface NSDictionary : NSObject
@end

/* CoreFoundation.tbd, where Xcode's SDK also binds it. */
@interface NSUserDefaults : NSObject
+ (NSUserDefaults *)standardUserDefaults;
- (NSInteger)integerForKey:(NSString *)key;
- (void)setInteger:(NSInteger)value forKey:(NSString *)key;
@end

/* Used only as a type; row and section come from a UIKit category. */
@interface NSIndexPath : NSObject
- (NSInteger)row;
- (NSInteger)section;
@end

MINISDK_BEGIN_C
NSString *NSStringFromClass(Class cls);
MINISDK_END_C

#endif
