/*
 * ios-app-build mini-SDK: hand-written declarations for the Objective-C root
 * class, a subset of Foundation and the libdispatch calls the samples use.
 * Written from public API names and signatures; no text from Apple's SDK.
 * See minisdk/types.h for the annotations.
 */
#ifndef MINISDK_FOUNDATION_H
#define MINISDK_FOUNDATION_H

#include <minisdk/types.h>

typedef NSUInteger NSStringEncoding;
enum { NSUTF8StringEncoding = 4 };

typedef NSUInteger NSSearchPathDirectory;
enum { NSDocumentDirectory = 9, NSCachesDirectory = 13 };

typedef NSUInteger NSSearchPathDomainMask;
enum { NSUserDomainMask = 1 };

typedef NSUInteger NSJSONReadingOptions;
typedef NSUInteger NSJSONWritingOptions;
enum { NSJSONWritingPrettyPrinted = 1 };

@class NSString, NSArray, NSDictionary, NSData, NSURL, NSError, NSDate;

/* State used by for (x in collection) loops. */
typedef struct {
    unsigned long state;
    __unsafe_unretained id *itemsPtr;
    unsigned long *mutationsPtr;
    unsigned long extra[5];
} NSFastEnumerationState;

MINISDK_CLASS(libobjc, 2.0)
__attribute__((objc_root_class))
@interface NSObject {
    Class isa;
}
+ (instancetype)alloc;
+ (instancetype)new;
+ (Class)class;
- (instancetype)init;
- (Class)class;
- (BOOL)isKindOfClass:(Class)cls;
- (BOOL)isEqual:(id)object;
- (BOOL)respondsToSelector:(SEL)selector;
- (NSString *)description;
@end

MINISDK_CLASS(Foundation, 2.0)
@interface NSString : NSObject
+ (instancetype)stringWithFormat:(NSString *)format, ...;
+ (instancetype)stringWithUTF8String:(const char *)bytes;
- (instancetype)initWithData:(NSData *)data encoding:(NSStringEncoding)encoding;
- (const char *)UTF8String;
- (NSUInteger)length;
- (BOOL)isEqualToString:(NSString *)other;
- (BOOL)hasPrefix:(NSString *)prefix;
- (BOOL)hasSuffix:(NSString *)suffix;
- (BOOL)containsString:(NSString *)other MINISDK_IOS(8.0);
- (NSString *)lowercaseString;
- (NSString *)stringByAppendingString:(NSString *)other;
- (NSString *)stringByAppendingPathComponent:(NSString *)component;
- (NSString *)stringByStandardizingPath;
- (NSString *)lastPathComponent;
- (NSString *)pathExtension;
- (NSData *)dataUsingEncoding:(NSStringEncoding)encoding;
- (NSInteger)integerValue;
- (double)doubleValue;
@end

MINISDK_CLASS(CoreFoundation, 2.0)
@interface NSArray : NSObject
+ (instancetype)arrayWithObjects:(const id[])objects count:(NSUInteger)count;
- (NSUInteger)count;
- (id)objectAtIndex:(NSUInteger)index;
- (id)objectAtIndexedSubscript:(NSUInteger)index;
- (id)firstObject;
- (BOOL)containsObject:(id)object;
- (NSString *)componentsJoinedByString:(NSString *)separator;
- (NSUInteger)countByEnumeratingWithState:(NSFastEnumerationState *)state
                                  objects:(__unsafe_unretained id[])buffer
                                    count:(NSUInteger)length;
@end

MINISDK_CLASS(CoreFoundation, 2.0)
@interface NSMutableArray : NSArray
+ (instancetype)array;
- (void)addObject:(id)object;
- (void)removeAllObjects;
@end

MINISDK_CLASS(CoreFoundation, 2.0)
@interface NSDictionary : NSObject
+ (instancetype)dictionaryWithObjects:(const id[])objects forKeys:(const id[])keys count:(NSUInteger)count;
- (NSUInteger)count;
- (id)objectForKey:(id)key;
- (id)objectForKeyedSubscript:(id)key;
@end

MINISDK_CLASS(Foundation, 2.0)
@interface NSValue : NSObject
/* From a UIKit category. */
- (CGRect)CGRectValue;
@end

MINISDK_CLASS(CoreFoundation, 2.0)
@interface NSNumber : NSValue
+ (NSNumber *)numberWithInteger:(NSInteger)value;
+ (NSNumber *)numberWithDouble:(double)value;
+ (NSNumber *)numberWithBool:(BOOL)value;
- (NSInteger)integerValue;
- (double)doubleValue;
- (BOOL)boolValue;
@end

MINISDK_CLASS(CoreFoundation, 2.0)
@interface NSData : NSObject
+ (instancetype)dataWithContentsOfFile:(NSString *)path;
+ (instancetype)dataWithContentsOfURL:(NSURL *)url;
- (NSUInteger)length;
- (BOOL)writeToURL:(NSURL *)url atomically:(BOOL)atomically;
@end

MINISDK_CLASS(CoreFoundation, 2.0)
@interface NSURL : NSObject
+ (instancetype)URLWithString:(NSString *)string;
+ (instancetype)fileURLWithPath:(NSString *)path;
- (NSString *)absoluteString;
- (NSString *)scheme;
- (NSString *)host;
- (NSString *)path;
- (NSURL *)URLByAppendingPathComponent:(NSString *)component;
@end

MINISDK_CLASS(CoreFoundation, 2.0)
@interface NSError : NSObject
- (NSInteger)code;
- (NSString *)localizedDescription;
@end

MINISDK_CLASS(CoreFoundation, 2.0)
@interface NSDate : NSObject
+ (instancetype)date;
+ (instancetype)dateWithTimeIntervalSince1970:(NSTimeInterval)seconds;
- (NSTimeInterval)timeIntervalSince1970;
@end

MINISDK_CLASS(CoreFoundation, 2.0)
@interface NSUserDefaults : NSObject
+ (NSUserDefaults *)standardUserDefaults;
- (NSInteger)integerForKey:(NSString *)key;
- (void)setInteger:(NSInteger)value forKey:(NSString *)key;
- (id)objectForKey:(NSString *)key;
- (void)setObject:(id)value forKey:(NSString *)key;
@end

MINISDK_CLASS(CoreFoundation, 2.0)
@interface NSTimer : NSObject
+ (NSTimer *)scheduledTimerWithTimeInterval:(NSTimeInterval)interval
                                    repeats:(BOOL)repeats
                                      block:(void (^)(NSTimer *timer))block MINISDK_IOS(10.0);
- (void)invalidate;
@end

MINISDK_CLASS(CoreFoundation, 2.0)
@interface NSRunLoop : NSObject
+ (NSRunLoop *)mainRunLoop;
+ (NSRunLoop *)currentRunLoop;
@end

MINISDK_DATA(CoreFoundation, 2.0) extern NSString *const NSRunLoopCommonModes;
MINISDK_DATA(CoreFoundation, 2.0) extern NSString *const NSDefaultRunLoopMode;

MINISDK_CLASS(Foundation, 2.0)
@interface NSNotification : NSObject
- (NSString *)name;
- (id)object;
- (NSDictionary *)userInfo;
@end

@class NSOperationQueue;

MINISDK_CLASS(Foundation, 2.0)
@interface NSNotificationCenter : NSObject
+ (NSNotificationCenter *)defaultCenter;
- (void)addObserver:(id)observer selector:(SEL)selector name:(NSString *)name object:(id)object;
- (id)addObserverForName:(NSString *)name
                  object:(id)object
                   queue:(NSOperationQueue *)queue
              usingBlock:(void (^)(NSNotification *notification))block MINISDK_IOS(4.0);
- (void)removeObserver:(id)observer;
- (void)postNotificationName:(NSString *)name object:(id)object;
@end

MINISDK_CLASS(Foundation, 2.0)
@interface NSOperationQueue : NSObject
+ (NSOperationQueue *)mainQueue MINISDK_IOS(4.0);
- (void)addOperationWithBlock:(void (^)(void))block MINISDK_IOS(4.0);
@end

MINISDK_CLASS(Foundation, 2.0)
@interface NSIndexPath : NSObject
+ (instancetype)indexPathForRow:(NSInteger)row inSection:(NSInteger)section;
+ (instancetype)indexPathForItem:(NSInteger)item inSection:(NSInteger)section MINISDK_IOS(6.0);
/* row, section and item come from UIKit categories. */
- (NSInteger)row;
- (NSInteger)section;
- (NSInteger)item MINISDK_IOS(6.0);
@end

MINISDK_CLASS(Foundation, 2.0)
@interface NSBundle : NSObject
+ (NSBundle *)mainBundle;
- (NSString *)bundlePath;
- (NSString *)resourcePath;
- (NSString *)bundleIdentifier;
- (id)objectForInfoDictionaryKey:(NSString *)key;
@end

MINISDK_CLASS(Foundation, 2.0)
@interface NSProcessInfo : NSObject
+ (NSProcessInfo *)processInfo;
- (NSArray *)arguments;
@end

MINISDK_CLASS(Foundation, 2.0)
@interface NSFileManager : NSObject
+ (NSFileManager *)defaultManager;
- (BOOL)fileExistsAtPath:(NSString *)path;
- (BOOL)fileExistsAtPath:(NSString *)path isDirectory:(BOOL *)isDirectory;
- (NSArray *)URLsForDirectory:(NSSearchPathDirectory)directory inDomains:(NSSearchPathDomainMask)domains MINISDK_IOS(4.0);
- (BOOL)removeItemAtURL:(NSURL *)url error:(NSError **)error MINISDK_IOS(4.0);
@end

MINISDK_CLASS(Foundation, 5.0)
@interface NSJSONSerialization : NSObject
+ (id)JSONObjectWithData:(NSData *)data options:(NSJSONReadingOptions)options error:(NSError **)error;
+ (NSData *)dataWithJSONObject:(id)object options:(NSJSONWritingOptions)options error:(NSError **)error;
@end

MINISDK_CLASS(Foundation, 2.0)
@interface NSURLRequest : NSObject
+ (instancetype)requestWithURL:(NSURL *)url;
- (NSURL *)URL;
@end

MINISDK_CLASS(Foundation, 2.0)
@interface NSURLResponse : NSObject
- (NSURL *)URL;
@end

MINISDK_CLASS(Foundation, 2.0)
@interface NSHTTPURLResponse : NSURLResponse
- (instancetype)initWithURL:(NSURL *)url
                 statusCode:(NSInteger)statusCode
                HTTPVersion:(NSString *)version
               headerFields:(NSDictionary *)headers MINISDK_IOS(5.0);
- (NSInteger)statusCode;
@end

MINISDK_CLASS(Foundation, 7.0)
@interface NSURLSessionTask : NSObject
- (void)resume;
- (void)cancel;
@end

MINISDK_CLASS(Foundation, 7.0)
@interface NSURLSessionDataTask : NSURLSessionTask
@end

MINISDK_CLASS(Foundation, 7.0)
@interface NSURLSession : NSObject
+ (NSURLSession *)sharedSession;
- (NSURLSessionDataTask *)dataTaskWithURL:(NSURL *)url
                        completionHandler:(void (^)(NSData *data, NSURLResponse *response, NSError *error))handler;
@end

MINISDK_BEGIN_C
MINISDK_FUNC(Foundation, 2.0) NSString *NSStringFromClass(Class cls);
MINISDK_FUNC(Foundation, 2.0) NSString *NSHomeDirectory(void);
MINISDK_END_C

/* libdispatch, exported through libSystem. The queue type is kept opaque. */
typedef struct minisdk_dispatch_queue *dispatch_queue_t;
MINISDK_BEGIN_C
MINISDK_DATA(libSystem, 4.0) extern struct minisdk_dispatch_queue _dispatch_main_q;
MINISDK_FUNC(libSystem, 4.0) void dispatch_async(dispatch_queue_t queue, void (^block)(void));
MINISDK_END_C
#define dispatch_get_main_queue() (&_dispatch_main_q)

#endif
