#ifndef NOTIFY_STORE_H
#define NOTIFY_STORE_H

// Questions asked with termios notify --ask and the answers to them, kept as
// small JSON files so an answer survives the app being terminated and
// relaunched to receive it. The directory is in the app's private storage,
// which guest programs cannot reach; records are still read as untrusted
// (types checked, size limited, links and FIFOs refused). Foundation only, so
// it is unit-tested on macOS.
//
// Each question has a random nonce, also carried in the notification. An
// answer counts only for the question with the same nonce, so asking again
// with the same id makes the earlier waiter's question stale instead of
// letting two waiters race for one answer.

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
// A new random nonce for a question.
+ (NSString *)newNonce;
// A category identifier that depends only on the options, the reply flag and
// whether answering needs the device unlocked.
+ (NSString *)categoryForOptions:(NSArray<NSString *> *)options reply:(BOOL)reply
        authentication:(BOOL)authentication;
// Exit status for an answer: 0 for an option or a reply, 1 otherwise.
+ (int)exitStatusForAnswer:(NSDictionary *)answer;

// Records a question, replacing any earlier one with the same id (and its answer).
- (BOOL)recordQuestion:(NSString *)identifier nonce:(NSString *)nonce options:(NSArray<NSString *> *)options
                 reply:(BOOL)reply category:(NSString *)category error:(NSError **)error;
// {"id", "nonce", "options", "reply", "category", "time"}, types checked, or nil.
- (NSDictionary *)question:(NSString *)identifier;
// Records an answer for the question with this id and nonce; refused (NO)
// when no such question is recorded. A later answer replaces an earlier one.
- (BOOL)recordAnswer:(NSString *)identifier nonce:(NSString *)nonce kind:(NSString *)kind value:(NSString *)value
               error:(NSError **)error;
// {"id", "nonce", "kind", "value", "time"} for the question with this nonce,
// types checked, or nil.
- (NSDictionary *)answer:(NSString *)identifier nonce:(NSString *)nonce;
// Removes the question and its answer when the nonce matches (nil: always).
- (void)remove:(NSString *)identifier nonce:(NSString *)nonce;
// Questions that have no answer yet, as -question: gives them, oldest first,
// at most limit of them (the sessions screen shows them with their buttons).
- (NSArray<NSDictionary *> *)unansweredQuestions:(NSUInteger)limit;
// Category identifiers of recorded questions.
- (NSSet<NSString *> *)categoriesInUse;
// Removes records last written before now minus age; returns how many files went.
- (NSUInteger)pruneOlderThan:(NSTimeInterval)age now:(NSDate *)now;

@end

#endif
