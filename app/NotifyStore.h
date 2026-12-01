#ifndef NOTIFY_STORE_H
#define NOTIFY_STORE_H

// Questions asked with termios-notify --ask and the answers to them, kept as
// small JSON files so an answer survives the app being terminated and
// relaunched to receive it. Foundation only, so it is unit-tested on macOS.

#import <Foundation/Foundation.h>

// Answer kinds.
extern NSString *const NotifyAnswerOption;  // a button; "value" is its label
extern NSString *const NotifyAnswerReply;   // typed text; "value" is the text
extern NSString *const NotifyAnswerDismiss; // the notification was dismissed
extern NSString *const NotifyAnswerOpen;    // the notification itself was tapped

// Action identifiers used in notification categories.
extern NSString *const NotifyReplyActionIdentifier;
NSString *NotifyOptionActionIdentifier(NSUInteger index);
// The option index for an action identifier made by NotifyOptionActionIdentifier, or NSNotFound.
NSUInteger NotifyOptionIndex(NSString *actionIdentifier);

@interface NotifyStore : NSObject

- (instancetype)initWithDirectory:(NSString *)directory;
@property (readonly) NSString *directory;

// 1 to 64 characters from A-Z a-z 0-9 . _ -, not starting with a dot.
+ (BOOL)validIdentifier:(NSString *)identifier;
// A category identifier that depends only on the options, the reply flag and
// whether answering needs the device unlocked.
+ (NSString *)categoryForOptions:(NSArray<NSString *> *)options reply:(BOOL)reply
        authentication:(BOOL)authentication;
// Exit status for an answer: 0 for an option or a reply, 1 otherwise.
+ (int)exitStatusForAnswer:(NSDictionary *)answer;

- (BOOL)recordQuestion:(NSString *)identifier options:(NSArray<NSString *> *)options reply:(BOOL)reply
                 error:(NSError **)error;
// {"id", "options", "reply", "time"} or nil.
- (NSDictionary *)question:(NSString *)identifier;
// Records an answer of a kind above. A later answer replaces an earlier one.
- (BOOL)recordAnswer:(NSString *)identifier kind:(NSString *)kind value:(NSString *)value
               error:(NSError **)error;
// {"id", "kind", "value", "time"} or nil.
- (NSDictionary *)answer:(NSString *)identifier;
// Removes the question and its answer.
- (void)remove:(NSString *)identifier;
// Removes records last written before now minus age; returns how many files went.
- (NSUInteger)pruneOlderThan:(NSTimeInterval)age now:(NSDate *)now;

@end

#endif
