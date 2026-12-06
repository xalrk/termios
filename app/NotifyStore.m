// Notification questions and answers on disk (see NotifyStore.h).

#import "NotifyStore.h"
#include <errno.h>
#include <stdlib.h>
#include <sys/stat.h>
#include "SafeFile.h"

#define RECORD_LIMIT (64 * 1024)
#define RECORD_DEPTH 4
#define MAX_OPTIONS 16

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

static BOOL is_text(id value) {
    return [value isKindOfClass:NSString.class];
}

@implementation NotifyStore

- (instancetype)initWithDirectory:(NSString *)directory {
    if (self = [super init])
        _directory = [directory copy];
    return self;
}

+ (BOOL)validIdentifier:(NSString *)identifier {
    if (!is_text(identifier) || identifier.length == 0 || identifier.length > 64 || [identifier hasPrefix:@"."])
        return NO;
    NSCharacterSet *allowed = [NSCharacterSet characterSetWithCharactersInString:
            @"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-"];
    return [identifier rangeOfCharacterFromSet:allowed.invertedSet].location == NSNotFound;
}

+ (NSString *)newNonce {
    uint8_t bytes[16];
    arc4random_buf(bytes, sizeof(bytes));
    NSMutableString *nonce = [NSMutableString string];
    for (size_t i = 0; i < sizeof(bytes); i++)
        [nonce appendFormat:@"%02x", bytes[i]];
    return nonce;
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
    return is_text(kind) && ([kind isEqualToString:NotifyAnswerOption] ||
            [kind isEqualToString:NotifyAnswerReply]) ? 0 : 1;
}

- (NSString *)nameFor:(NSString *)identifier suffix:(NSString *)suffix {
    return [NSString stringWithFormat:@"%@.%@.json", identifier, suffix];
}

- (BOOL)directoryReady:(NSError **)error {
    struct stat st;
    const char *path = self.directory.fileSystemRepresentation;
    if (lstat(path, &st) == 0) {
        if (S_ISDIR(st.st_mode))
            return YES;
        unlink(path); // a link or anything else where the directory belongs
    }
    if (mkdir(path, 0700) == 0 || errno == EEXIST)
        return YES;
    if (error != NULL)
        *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:errno userInfo:nil];
    return NO;
}

- (BOOL)write:(NSDictionary *)object name:(NSString *)name error:(NSError **)error {
    if (![self directoryReady:error])
        return NO;
    NSData *data = [NSJSONSerialization dataWithJSONObject:object options:NSJSONWritingSortedKeys error:error];
    if (data == nil)
        return NO;
    int err = safe_write_atomic(self.directory.fileSystemRepresentation, name.UTF8String, data.bytes, data.length);
    if (err != 0 && error != NULL)
        *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:-err userInfo:nil];
    return err == 0;
}

- (NSDictionary *)read:(NSString *)name {
    NSString *path = [self.directory stringByAppendingPathComponent:name];
    char *bytes = NULL;
    size_t length = 0;
    if (safe_read(path.fileSystemRepresentation, RECORD_LIMIT, &bytes, &length) != 0)
        return nil;
    bool shallow = safe_json_depth_ok(bytes, length, RECORD_DEPTH);
    NSData *data = [NSData dataWithBytesNoCopy:bytes length:length freeWhenDone:YES];
    if (!shallow)
        return nil;
    id object = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
    return [object isKindOfClass:NSDictionary.class] ? object : nil;
}

- (BOOL)recordQuestion:(NSString *)identifier nonce:(NSString *)nonce options:(NSArray<NSString *> *)options
                 reply:(BOOL)reply category:(NSString *)category error:(NSError **)error {
    if (![NotifyStore validIdentifier:identifier] || !is_text(nonce) || nonce.length == 0) {
        if (error != NULL)
            *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:EINVAL userInfo:nil];
        return NO;
    }
    // A new question with the same id starts without an answer.
    unlink([self.directory stringByAppendingPathComponent:[self nameFor:identifier suffix:@"answer"]]
            .fileSystemRepresentation);
    return [self write:@{
        @"id": identifier,
        @"nonce": nonce,
        @"options": options ?: @[],
        @"reply": @(reply),
        @"category": category ?: @"",
        @"time": @(NSDate.date.timeIntervalSince1970),
    } name:[self nameFor:identifier suffix:@"question"] error:error];
}

- (NSDictionary *)question:(NSString *)identifier {
    if (![NotifyStore validIdentifier:identifier])
        return nil;
    NSDictionary *raw = [self read:[self nameFor:identifier suffix:@"question"]];
    if (raw == nil || !is_text(raw[@"nonce"]))
        return nil;
    NSMutableArray *options = [NSMutableArray array];
    if ([raw[@"options"] isKindOfClass:NSArray.class])
        for (id option in raw[@"options"])
            if (is_text(option) && options.count < MAX_OPTIONS)
                [options addObject:option];
    return @{
        @"id": identifier,
        @"nonce": raw[@"nonce"],
        @"options": options,
        @"reply": @([raw[@"reply"] isKindOfClass:NSNumber.class] && [raw[@"reply"] boolValue]),
        @"category": is_text(raw[@"category"]) ? raw[@"category"] : @"",
        @"time": [raw[@"time"] isKindOfClass:NSNumber.class] ? raw[@"time"] : @0,
    };
}

- (BOOL)recordAnswer:(NSString *)identifier nonce:(NSString *)nonce kind:(NSString *)kind value:(NSString *)value
               error:(NSError **)error {
    NSDictionary *question = [self question:identifier];
    if (question == nil || !is_text(nonce) || ![question[@"nonce"] isEqualToString:nonce] || !is_text(kind)) {
        if (error != NULL)
            *error = [NSError errorWithDomain:NSPOSIXErrorDomain code:ENOENT userInfo:nil];
        return NO;
    }
    return [self write:@{
        @"id": identifier,
        @"nonce": nonce,
        @"kind": kind,
        @"value": is_text(value) ? value : @"",
        @"time": @(NSDate.date.timeIntervalSince1970),
    } name:[self nameFor:identifier suffix:@"answer"] error:error];
}

- (NSDictionary *)answer:(NSString *)identifier nonce:(NSString *)nonce {
    if (![NotifyStore validIdentifier:identifier] || !is_text(nonce))
        return nil;
    NSDictionary *raw = [self read:[self nameFor:identifier suffix:@"answer"]];
    if (raw == nil || !is_text(raw[@"nonce"]) || ![raw[@"nonce"] isEqualToString:nonce])
        return nil;
    NSString *kind = raw[@"kind"];
    NSArray *kinds = @[NotifyAnswerOption, NotifyAnswerReply, NotifyAnswerDismiss, NotifyAnswerOpen];
    if (!is_text(kind) || ![kinds containsObject:kind])
        return nil;
    return @{
        @"id": identifier,
        @"nonce": nonce,
        @"kind": kind,
        @"value": is_text(raw[@"value"]) ? raw[@"value"] : @"",
        @"time": [raw[@"time"] isKindOfClass:NSNumber.class] ? raw[@"time"] : @0,
    };
}

- (void)remove:(NSString *)identifier nonce:(NSString *)nonce {
    if (![NotifyStore validIdentifier:identifier])
        return;
    if (nonce != nil && ![[self question:identifier][@"nonce"] isEqual:nonce])
        return;
    for (NSString *suffix in @[@"question", @"answer"])
        unlink([self.directory stringByAppendingPathComponent:[self nameFor:identifier suffix:suffix]]
                .fileSystemRepresentation);
}

- (NSArray<NSDictionary *> *)unansweredQuestions:(NSUInteger)limit {
    NSMutableArray<NSDictionary *> *questions = [NSMutableArray array];
    for (NSString *name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:self.directory error:nil]) {
        if (![name hasSuffix:@".question.json"])
            continue;
        NSDictionary *question = [self question:[name substringToIndex:name.length - @".question.json".length]];
        if (question != nil && [self answer:question[@"id"] nonce:question[@"nonce"]] == nil)
            [questions addObject:question];
    }
    [questions sortUsingDescriptors:@[[NSSortDescriptor sortDescriptorWithKey:@"time" ascending:YES],
            [NSSortDescriptor sortDescriptorWithKey:@"id" ascending:YES]]];
    if (questions.count > limit)
        [questions removeObjectsInRange:NSMakeRange(limit, questions.count - limit)];
    return questions;
}

- (NSSet<NSString *> *)categoriesInUse {
    NSMutableSet *categories = [NSMutableSet set];
    for (NSString *name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:self.directory error:nil]) {
        if (![name hasSuffix:@".question.json"])
            continue;
        NSString *identifier = [name substringToIndex:name.length - @".question.json".length];
        NSString *category = [self question:identifier][@"category"];
        if (category.length > 0)
            [categories addObject:category];
    }
    return categories;
}

- (NSUInteger)pruneOlderThan:(NSTimeInterval)age now:(NSDate *)now {
    struct stat st;
    if (lstat(self.directory.fileSystemRepresentation, &st) != 0 || !S_ISDIR(st.st_mode))
        return 0;
    NSUInteger removed = 0;
    for (NSString *name in [NSFileManager.defaultManager contentsOfDirectoryAtPath:self.directory error:nil]) {
        NSString *path = [self.directory stringByAppendingPathComponent:name];
        if (lstat(path.fileSystemRepresentation, &st) != 0)
            continue;
        // Anything but a regular file does not belong here; unlink never follows.
        if (!S_ISREG(st.st_mode) || ([name hasSuffix:@".json"] && [now timeIntervalSince1970] - st.st_mtime > age)) {
            if (!S_ISDIR(st.st_mode) && unlink(path.fileSystemRepresentation) == 0)
                removed++;
        }
    }
    return removed;
}

@end
