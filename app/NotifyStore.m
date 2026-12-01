// Notification questions and answers on disk (see NotifyStore.h).

#import "NotifyStore.h"
#include <errno.h>
#include <TargetConditionals.h>

NSString *const NotifyAnswerOption = @"option";
NSString *const NotifyAnswerReply = @"reply";
NSString *const NotifyAnswerDismiss = @"dismiss";
NSString *const NotifyAnswerOpen = @"open";
NSString *const NotifyReplyActionIdentifier = @"termios.reply";

static NSString *const OptionPrefix = @"termios.option.";

NSString *NotifyOptionActionIdentifier(NSUInteger index) {
    return [NSString stringWithFormat:@"%@%lu", OptionPrefix, (unsigned long) index];
}

NSUInteger NotifyOptionIndex(NSString *actionIdentifier) {
    if (![actionIdentifier hasPrefix:OptionPrefix])
        return NSNotFound;
    NSString *digits = [actionIdentifier substringFromIndex:OptionPrefix.length];
    if (digits.length == 0 || digits.length > 4 ||
            [digits rangeOfCharacterFromSet:NSCharacterSet.decimalDigitCharacterSet.invertedSet].location != NSNotFound)
        return NSNotFound;
    return (NSUInteger) digits.integerValue;
}

@implementation NotifyStore

- (instancetype)initWithDirectory:(NSString *)directory {
    if (self = [super init])
        _directory = [directory copy];
    return self;
}

+ (BOOL)validIdentifier:(NSString *)identifier {
    if (identifier.length == 0 || identifier.length > 64 || [identifier hasPrefix:@"."])
        return NO;
    NSCharacterSet *allowed = [NSCharacterSet characterSetWithCharactersInString:
            @"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-"];
    return [identifier rangeOfCharacterFromSet:allowed.invertedSet].location == NSNotFound;
}

+ (NSString *)categoryForOptions:(NSArray<NSString *> *)options reply:(BOOL)reply
        authentication:(BOOL)authentication {
    // FNV-1a over the labels, each terminated by a zero byte.
    uint64_t hash = 0xcbf29ce484222325ULL;
    for (NSString *option in options) {
        NSData *bytes = [option dataUsingEncoding:NSUTF8StringEncoding];
        const uint8_t *p = bytes.bytes;
        for (NSUInteger i = 0; i <= bytes.length; i++) {
            hash ^= i < bytes.length ? p[i] : 0;
            hash *= 0x100000001b3ULL;
        }
    }
    return [NSString stringWithFormat:@"termios.ask.%lu.%d%d.%016llx", (unsigned long) options.count,
            reply ? 1 : 0, authentication ? 1 : 0, (unsigned long long) hash];
}

+ (int)exitStatusForAnswer:(NSDictionary *)answer {
    NSString *kind = answer[@"kind"];
    return [kind isEqualToString:NotifyAnswerOption] || [kind isEqualToString:NotifyAnswerReply] ? 0 : 1;
}

- (NSString *)pathFor:(NSString *)identifier suffix:(NSString *)suffix {
    return [self.directory stringByAppendingPathComponent:
            [NSString stringWithFormat:@"%@.%@.json", identifier, suffix]];
}

- (BOOL)write:(NSDictionary *)object to:(NSString *)path error:(NSError **)error {
    if (![NSFileManager.defaultManager createDirectoryAtPath:self.directory withIntermediateDirectories:YES
            attributes:nil error:error])
        return NO;
    NSData *data = [NSJSONSerialization dataWithJSONObject:object options:NSJSONWritingSortedKeys error:error];
    if (data == nil)
        return NO;
    NSDataWritingOptions options = NSDataWritingAtomic;
#if TARGET_OS_IPHONE
    // Readable and writable while the phone is locked, after the first unlock.
    options |= NSDataWritingFileProtectionCompleteUntilFirstUserAuthentication;
#endif
    return [data writeToFile:path options:options error:error];
}

- (NSDictionary *)read:(NSString *)path {
    NSData *data = [NSData dataWithContentsOfFile:path];
    if (data == nil)
        return nil;
    id object = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    return [object isKindOfClass:NSDictionary.class] ? object : nil;
}

- (BOOL)recordQuestion:(NSString *)identifier options:(NSArray<NSString *> *)options reply:(BOOL)reply
                 error:(NSError **)error {
    if (![NotifyStore validIdentifier:identifier]) {
        if (error != NULL)
            *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:EINVAL userInfo:nil];
        return NO;
    }
    // A new question with the same id starts without an answer.
    [NSFileManager.defaultManager removeItemAtPath:[self pathFor:identifier suffix:@"answer"] error:nil];
    return [self write:@{
        @"id": identifier,
        @"options": options ?: @[],
        @"reply": @(reply),
        @"time": @(NSDate.date.timeIntervalSince1970),
    } to:[self pathFor:identifier suffix:@"question"] error:error];
}

- (NSDictionary *)question:(NSString *)identifier {
    if (![NotifyStore validIdentifier:identifier])
        return nil;
    return [self read:[self pathFor:identifier suffix:@"question"]];
}

- (BOOL)recordAnswer:(NSString *)identifier kind:(NSString *)kind value:(NSString *)value
               error:(NSError **)error {
    if (![NotifyStore validIdentifier:identifier]) {
        if (error != NULL)
            *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:EINVAL userInfo:nil];
        return NO;
    }
    return [self write:@{
        @"id": identifier,
        @"kind": kind,
        @"value": value ?: @"",
        @"time": @(NSDate.date.timeIntervalSince1970),
    } to:[self pathFor:identifier suffix:@"answer"] error:error];
}

- (NSDictionary *)answer:(NSString *)identifier {
    if (![NotifyStore validIdentifier:identifier])
        return nil;
    return [self read:[self pathFor:identifier suffix:@"answer"]];
}

- (void)remove:(NSString *)identifier {
    if (![NotifyStore validIdentifier:identifier])
        return;
    [NSFileManager.defaultManager removeItemAtPath:[self pathFor:identifier suffix:@"question"] error:nil];
    [NSFileManager.defaultManager removeItemAtPath:[self pathFor:identifier suffix:@"answer"] error:nil];
}

- (NSUInteger)pruneOlderThan:(NSTimeInterval)age now:(NSDate *)now {
    NSUInteger removed = 0;
    NSFileManager *manager = NSFileManager.defaultManager;
    for (NSString *name in [manager contentsOfDirectoryAtPath:self.directory error:nil]) {
        if (![name hasSuffix:@".json"])
            continue;
        NSString *path = [self.directory stringByAppendingPathComponent:name];
        NSDate *modified = [manager attributesOfItemAtPath:path error:nil].fileModificationDate;
        if (modified != nil && [now timeIntervalSinceDate:modified] > age && [manager removeItemAtPath:path error:nil])
            removed++;
    }
    return removed;
}

@end
