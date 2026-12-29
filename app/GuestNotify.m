// termios notify: local notifications, with questions answered from the lock
// screen. Without push, an answer reaches the app only while it runs (kept
// alive) or when iOS launches it in the background to deliver the response;
// both paths store the answer, where a waiting command or a later
// `termios notify --collect ID` finds it.

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <UserNotifications/UserNotifications.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#import "GuestCommandsSupport.h"
#import "GuestPolicy.h"
#import "KeepAlive.h"
#import "SigningExpiry.h"
#import "KeepAliveInternal.h"
#import "NotifyStore.h"

#define AUTHORIZATION_TIMEOUT_SECONDS 120
#define SYSTEM_TIMEOUT_SECONDS 10
#define MAX_OPTIONS 4
#define MAX_CATEGORIES 32      // evicted oldest first once no stored question uses them
#define HARD_MAX_CATEGORIES 64
#define ANSWER_POLL_SECONDS 2.0
#define STORE_AGE_SECONDS (7 * 24 * 3600)
#define IMAGE_LIMIT ((size_t) 10 << 20) // iOS takes images up to 10 MB in a notification
#define TAP_FRONT_SECONDS 5.0           // how long a tap may take to bring the app to the front
#define USAGE \
    "usage: %s [-t TITLE] [OPTIONS] [--] MESSAGE...\n" \
    "       %s --ask QUESTION [--option LABEL...] [--reply] [--tap] [--wait SECONDS] [OPTIONS]\n" \
    "       %s --collect ID [--wait SECONDS]\n" \
    "       %s --list | --remove ID | --clear\n"

static NSString *const CategoriesKey = @"TermiosNotifyCategories";
static NSString *const UserInfoID = @"termios_id";
static NSString *const UserInfoOptions = @"termios_options";
static NSString *const UserInfoNonce = @"termios_nonce";
static NSString *const UserInfoQuiet = @"termios_quiet";

static NotifyStore *store(void) {
    static NotifyStore *store;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        store = [[NotifyStore alloc] initWithDirectory:
                [journal_state_directory() stringByAppendingPathComponent:@"notify"]];
    });
    return store;
}

// Signalled whenever an answer is stored.
static NSCondition *answers(void) {
    static NSCondition *condition;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        condition = [NSCondition new];
    });
    return condition;
}

// Records an answer only while the question has none: the notification and
// the sessions screen can answer the same question at the same moment, and
// the program may already have read the first answer. The check and the
// write are one step for both.
static bool record_first_answer(NSString *identifier, NSString *nonce, NSString *kind, NSString *value) {
    static NSObject *lock;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        lock = [NSObject new];
    });
    @synchronized (lock) {
        return [store() answer:identifier nonce:nonce] == nil &&
                [store() recordAnswer:identifier nonce:nonce kind:kind value:value error:nil];
    }
}

// --- Delegate ---

@interface GuestNotifyDelegate : NSObject <UNUserNotificationCenterDelegate>
@end

@implementation GuestNotifyDelegate

- (void)userNotificationCenter:(UNUserNotificationCenter *)center
       willPresentNotification:(UNNotification *)notification
         withCompletionHandler:(void (^)(UNNotificationPresentationOptions))completionHandler {
    BOOL quiet = [notification.request.content.userInfo[UserInfoQuiet] boolValue];
    UNNotificationPresentationOptions options = UNNotificationPresentationOptionList;
    if (!quiet)
        options |= UNNotificationPresentationOptionBanner | UNNotificationPresentationOptionSound;
    completionHandler(options);
}

- (void)userNotificationCenter:(UNUserNotificationCenter *)center
didReceiveNotificationResponse:(UNNotificationResponse *)response
         withCompletionHandler:(void (^)(void))completionHandler {
    NSDictionary *info = response.notification.request.content.userInfo;
    NSString *identifier = info[UserInfoID];
    if (![identifier isKindOfClass:NSString.class] || ![NotifyStore validIdentifier:identifier]) {
        completionHandler();
        return;
    }
    NSString *action = response.actionIdentifier;
    NSString *kind = NotifyAnswerOpen;
    NSString *value = @"";
    if ([action isEqualToString:UNNotificationDismissActionIdentifier]) {
        kind = NotifyAnswerDismiss;
    } else if ([action isEqualToString:NotifyReplyActionIdentifier] &&
            [response isKindOfClass:UNTextInputNotificationResponse.class]) {
        kind = NotifyAnswerReply;
        value = ((UNTextInputNotificationResponse *) response).userText ?: @"";
    } else {
        NSUInteger index = NotifyOptionIndex(action);
        NSArray *options = info[UserInfoOptions];
        if (index != NSNotFound && [options isKindOfClass:NSArray.class] && index < options.count &&
                [options[index] isKindOfClass:NSString.class]) {
            kind = NotifyAnswerOption;
            value = options[index];
        }
    }
    // Stored only for the question that carries this nonce; a notification
    // of an older question with the same id is answered into nothing.
    NSString *nonce = info[UserInfoNonce];
    if ([nonce isKindOfClass:NSString.class])
        record_first_answer(identifier, nonce, kind, value);
    journal_event(@"notify-answer", [NSString stringWithFormat:@"%@ %@", identifier, kind]);
    // Launched or woken in the background for this answer: stay up briefly,
    // so a waiting program can act on it.
    keepalive_hold_briefly(@"answer");
    NSCondition *condition = answers();
    [condition lock];
    [condition broadcast];
    [condition unlock];
    completionHandler();
}

@end

static GuestNotifyDelegate *delegate;

// Main thread. Categories persist in the user defaults and are registered
// again at each launch, so a question asked before the app was terminated
// keeps its buttons.
static NSArray<NSDictionary *> *saved_categories(void) {
    NSArray *saved = [NSUserDefaults.standardUserDefaults arrayForKey:CategoriesKey];
    return saved ?: @[];
}

static UNNotificationCategory *make_category(NSDictionary *description) {
    NSArray *options = description[@"options"];
    BOOL reply = [description[@"reply"] boolValue];
    BOOL authentication = [description[@"auth"] boolValue];
    UNNotificationActionOptions actionOptions = authentication ? UNNotificationActionOptionAuthenticationRequired :
            UNNotificationActionOptionNone;
    NSMutableArray<UNNotificationAction *> *actions = [NSMutableArray array];
    if (reply)
        [actions addObject:[UNTextInputNotificationAction actionWithIdentifier:NotifyReplyActionIdentifier
                title:description[@"reply_label"] ?: @"Reply" options:actionOptions
                textInputButtonTitle:@"Send" textInputPlaceholder:description[@"placeholder"] ?: @""]];
    for (NSUInteger i = 0; i < options.count; i++)
        [actions addObject:[UNNotificationAction actionWithIdentifier:NotifyOptionActionIdentifier(i)
                title:[options[i] description] options:actionOptions]];
    return [UNNotificationCategory categoryWithIdentifier:description[@"id"] actions:actions intentIdentifiers:@[]
            options:UNNotificationCategoryOptionCustomDismissAction];
}

// Replaces this file's categories and keeps any other component's: the
// system call replaces the app's whole set.
static void register_categories(NSArray<NSDictionary *> *descriptions) {
    NSMutableSet *ours = [NSMutableSet set];
    for (NSDictionary *description in descriptions) {
        if ([description isKindOfClass:NSDictionary.class] && [description[@"id"] isKindOfClass:NSString.class] &&
                [description[@"options"] isKindOfClass:NSArray.class])
            [ours addObject:make_category(description)];
    }
    UNUserNotificationCenter *center = UNUserNotificationCenter.currentNotificationCenter;
    [center getNotificationCategoriesWithCompletionHandler:^(NSSet<UNNotificationCategory *> *existing) {
        NSMutableSet *all = [ours mutableCopy];
        for (UNNotificationCategory *category in existing)
            if (![category.identifier hasPrefix:@"termios.ask."])
                [all addObject:category];
        [center setNotificationCategories:all];
    }];
}

void guest_notify_launch(void) {
    if (delegate == nil)
        delegate = [GuestNotifyDelegate new];
    UNUserNotificationCenter.currentNotificationCenter.delegate = delegate;
    register_categories(saved_categories());
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        [store() pruneOlderThan:STORE_AGE_SECONDS now:NSDate.date];
    });
}

NSString *guest_notify_authorization(void) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block UNAuthorizationStatus status = UNAuthorizationStatusNotDetermined;
    __block BOOL answered = NO;
    [UNUserNotificationCenter.currentNotificationCenter getNotificationSettingsWithCompletionHandler:
            ^(UNNotificationSettings *settings) {
        status = settings.authorizationStatus;
        answered = YES;
        dispatch_semaphore_signal(done);
    }];
    // The completion handler runs on a queue of the system's, never main.
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)) != 0 || !answered)
        return @"unknown";
    switch (status) {
        case UNAuthorizationStatusAuthorized: return @"authorized";
        case UNAuthorizationStatusDenied: return @"denied";
        case UNAuthorizationStatusNotDetermined: return @"not determined";
        case UNAuthorizationStatusProvisional: return @"provisional";
        default: return @"unknown";
    }
}

void guest_notify_post(NSString *identifier, NSString *title, NSString *body, bool quiet, bool from_guest) {
    UNUserNotificationCenter *center = UNUserNotificationCenter.currentNotificationCenter;
    [center getNotificationSettingsWithCompletionHandler:^(UNNotificationSettings *settings) {
        if (settings.authorizationStatus != UNAuthorizationStatusAuthorized &&
                settings.authorizationStatus != UNAuthorizationStatusProvisional)
            return;
        UNMutableNotificationContent *content = [UNMutableNotificationContent new];
        content.title = title;
        // The same origin label as termios notify: the title is guest text.
        if (from_guest)
            content.subtitle = @"From a Linux program";
        content.body = body;
        if (!quiet)
            content.sound = UNNotificationSound.defaultSound;
        // Quiet updates (job progress) arrive without lighting the screen.
        content.interruptionLevel = quiet ? UNNotificationInterruptionLevelPassive :
                UNNotificationInterruptionLevelActive;
        content.userInfo = @{UserInfoQuiet: @(quiet)};
        [center addNotificationRequest:[UNNotificationRequest requestWithIdentifier:identifier content:content
                trigger:nil] withCompletionHandler:nil];
    }];
}

// --- Command ---

struct notify_options {
    const char *title;
    const char *subtitle;
    const char *identifier;
    const char *group;
    const char *sound;
    const char *level;
    const char *ask;
    const char *reply_label;
    const char *placeholder;
    const char *collect;
    const char *remove;
    const char *progress;
    const char *options[MAX_OPTIONS];
    int option_count;
    bool reply;
    bool no_auth;
    bool tap;
    const char *image;
    bool list;
    bool clear;
    bool json;
    bool wait_given;
    double wait;
    long badge; // -1 when not given
};

static int usage(int fd, const char *name) {
    guest_printf(fd, USAGE, name, name, name, name);
    return GUEST_EXIT_USAGE;
}

static void print_help(int fd, const char *name) {
    guest_printf(fd, USAGE, name, name, name, name);
    guest_printf(fd, "Posts a local notification, or asks a question answered from the lock screen.\n"
            "  -t, --title TITLE      title (default Termios)\n"
            "  --subtitle TEXT        subtitle, after the fixed \"From a Linux program\"\n"
            "  --id ID                replace the notification with this id, or name a question\n"
            "  --group NAME           group notifications with the same name\n"
            "  --sound default|none   sound (default: default); --silent is --sound none\n"
            "  --level active|passive passive notifications arrive without sound or lighting the screen\n"
            "  --badge N              set the app icon badge (0 clears it)\n"
            "  --progress N[/TOTAL]   show a progress bar (percent without TOTAL); quiet unless --sound\n"
            "  --ask QUESTION         ask; buttons come from --option, typed answers from --reply\n"
            "  --option LABEL         a button, up to %d\n"
            "  --reply                offer a text field; --reply-label and --placeholder name it\n"
            "  --no-auth              allow answering without unlocking the phone\n"
            "  --tap                  a tap on the notification that brings Termios to the front\n"
            "                         answers too (exit 0, nothing printed; \"tap\" with --json)\n"
            "  --image FILE           show a JPEG, PNG or GIF image (up to 10 MB) with it\n"
            "  --wait SECONDS         wait for the answer and print it (0 waits without a limit)\n"
            "  --collect ID           print the answer to an earlier question\n"
            "  --json                 print answers as JSON\n"
            "  --list                 list pending and delivered notifications as JSON lines\n"
            "  --remove ID            remove a notification and its question\n"
            "  --clear                remove notifications (the signing expiry warning stays)\n"
            "Exit status: 0 posted or answered, 1 dismissed or refused, 2 usage, 4 no answer in time.\n",
            MAX_OPTIONS);
}

static bool needs_value(int i, int argc, int fd, const char *name, const char *option) {
    if (i + 1 < argc)
        return true;
    guest_printf(fd, "%s: %s needs a value\n", name, option);
    return false;
}

// Returns the index of the first message word, or -1 after printing an error.
static int parse(int argc, char **argv, struct notify_options *o, int stderr_fd, const char *name) {
    *o = (struct notify_options) {.title = "Termios", .badge = -1};
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0)
            return i + 1;
        if (a[0] != '-' || a[1] == '\0')
            return i;
#define VALUE(field) do { if (!needs_value(i, argc, stderr_fd, name, a)) return -1; o->field = argv[++i]; } while (0)
        if (strcmp(a, "-t") == 0 || strcmp(a, "--title") == 0) VALUE(title);
        else if (strcmp(a, "--subtitle") == 0) VALUE(subtitle);
        else if (strcmp(a, "--id") == 0) VALUE(identifier);
        else if (strcmp(a, "--group") == 0) VALUE(group);
        else if (strcmp(a, "--sound") == 0) VALUE(sound);
        else if (strcmp(a, "--silent") == 0) o->sound = "none";
        else if (strcmp(a, "--level") == 0) VALUE(level);
        else if (strcmp(a, "--ask") == 0) VALUE(ask);
        else if (strcmp(a, "--reply-label") == 0) VALUE(reply_label);
        else if (strcmp(a, "--placeholder") == 0) VALUE(placeholder);
        else if (strcmp(a, "--collect") == 0) VALUE(collect);
        else if (strcmp(a, "--remove") == 0) VALUE(remove);
        else if (strcmp(a, "--progress") == 0) VALUE(progress);
        else if (strcmp(a, "--reply") == 0) o->reply = true;
        else if (strcmp(a, "--no-auth") == 0) o->no_auth = true;
        else if (strcmp(a, "--tap") == 0) o->tap = true;
        else if (strcmp(a, "--image") == 0) VALUE(image);
        else if (strcmp(a, "--list") == 0) o->list = true;
        else if (strcmp(a, "--clear") == 0) o->clear = true;
        else if (strcmp(a, "--json") == 0) o->json = true;
        else if (strcmp(a, "--option") == 0) {
            if (!needs_value(i, argc, stderr_fd, name, a))
                return -1;
            if (o->option_count >= MAX_OPTIONS) {
                guest_printf(stderr_fd, "%s: at most %d options\n", name, MAX_OPTIONS);
                return -1;
            }
            o->options[o->option_count++] = argv[++i];
        } else if (strcmp(a, "--wait") == 0) {
            if (!needs_value(i, argc, stderr_fd, name, a))
                return -1;
            if (!guest_parse_seconds(argv[++i], &o->wait)) {
                guest_printf(stderr_fd, "%s: --wait needs a number of seconds: %s\n", name, argv[i]);
                return -1;
            }
            o->wait_given = true;
        } else if (strcmp(a, "--badge") == 0) {
            if (!needs_value(i, argc, stderr_fd, name, a))
                return -1;
            char *end = NULL;
            o->badge = strtol(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0' || o->badge < 0 || o->badge > 99999) {
                guest_printf(stderr_fd, "%s: --badge needs a number from 0: %s\n", name, argv[i]);
                return -1;
            }
        } else {
            guest_printf(stderr_fd, "%s: unknown option %s\n", name, a);
            return -1;
        }
#undef VALUE
    }
    return i;
}

// Asks for permission on first use; later calls return the stored decision.
static int authorize(int stderr_fd, const char *name) {
    UNUserNotificationCenter *center = UNUserNotificationCenter.currentNotificationCenter;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block BOOL granted = NO;
    __block NSString *failure = nil;
    [center requestAuthorizationWithOptions:UNAuthorizationOptionAlert | UNAuthorizationOptionSound |
            UNAuthorizationOptionBadge completionHandler:^(BOOL allowed, NSError *error) {
        granted = allowed;
        failure = error.localizedDescription;
        dispatch_semaphore_signal(done);
    }];
    if (!guest_wait(done, AUTHORIZATION_TIMEOUT_SECONDS)) {
        if (!guest_cancelled())
            guest_printf(stderr_fd, "%s: no answer to the notification permission request\n", name);
        return 1;
    }
    if (!granted) {
        guest_printf(stderr_fd, "%s: notifications are not allowed for this app%s%s; enable them in Settings\n", name,
                failure != nil ? ": " : "", failure != nil ? failure.UTF8String : "");
        return 1;
    }
    return 0;
}

// Adds the category and waits until the system reports it, so the buttons are
// there when the notification arrives.
static void ensure_category(NSDictionary *description) {
    __block NSArray *all;
    keepalive_on_main(^{
        NSMutableArray *saved = [saved_categories() mutableCopy];
        NSUInteger existing = [saved indexOfObjectPassingTest:^BOOL(NSDictionary *d, NSUInteger i, BOOL *stop) {
            return [d isKindOfClass:NSDictionary.class] && [d[@"id"] isEqual:description[@"id"]];
        }];
        if (existing != NSNotFound)
            [saved removeObjectAtIndex:existing];
        [saved addObject:description];
        // Evict the oldest categories no stored question still uses, so a
        // delivered question keeps its buttons; past a hard limit, the oldest.
        NSSet *in_use = [store() categoriesInUse];
        for (NSUInteger i = 0; saved.count > MAX_CATEGORIES && i + 1 < saved.count;) {
            NSDictionary *old = saved[i];
            if ([old isKindOfClass:NSDictionary.class] && [in_use containsObject:old[@"id"] ?: @""])
                i++;
            else
                [saved removeObjectAtIndex:i];
        }
        while (saved.count > HARD_MAX_CATEGORIES)
            [saved removeObjectAtIndex:0];
        [NSUserDefaults.standardUserDefaults setObject:saved forKey:CategoriesKey];
        all = saved;
        register_categories(all);
    });
    for (int attempt = 0; attempt < 20; attempt++) {
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block BOOL present = NO;
        [UNUserNotificationCenter.currentNotificationCenter getNotificationCategoriesWithCompletionHandler:
                ^(NSSet<UNNotificationCategory *> *categories) {
            for (UNNotificationCategory *category in categories)
                if ([category.identifier isEqualToString:description[@"id"]])
                    present = YES;
            dispatch_semaphore_signal(done);
        }];
        if (!guest_wait(done, 1) || present || guest_cancelled())
            return;
        usleep(100 * 1000);
    }
}

static int post(UNNotificationRequest *request, int stderr_fd, const char *name) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block NSString *failure = nil;
    [UNUserNotificationCenter.currentNotificationCenter addNotificationRequest:request
            withCompletionHandler:^(NSError *error) {
        failure = error.localizedDescription;
        dispatch_semaphore_signal(done);
    }];
    if (!guest_wait(done, SYSTEM_TIMEOUT_SECONDS)) {
        if (!guest_cancelled())
            guest_printf(stderr_fd, "%s: no answer from the notification system\n", name);
        return 1;
    }
    if (failure != nil) {
        guest_printf(stderr_fd, "%s: %s\n", name, failure.UTF8String);
        return 1;
    }
    return 0;
}

// Notifications the app itself schedules (the signing expiry warning): a
// Linux program cannot replace, remove or clear them.
static BOOL app_owned(NSString *identifier) {
    return [identifier isEqualToString:@SIGNING_EXPIRY_REQUEST];
}

// The pending and delivered notifications, except the app's own. Returns
// once both are gone or after five seconds.
static void clear_notifications(void) {
    UNUserNotificationCenter *center = UNUserNotificationCenter.currentNotificationCenter;
    dispatch_group_t group = dispatch_group_create();
    dispatch_group_enter(group);
    [center getPendingNotificationRequestsWithCompletionHandler:^(NSArray<UNNotificationRequest *> *requests) {
        NSMutableArray<NSString *> *identifiers = [NSMutableArray array];
        for (UNNotificationRequest *request in requests) {
            if (!app_owned(request.identifier))
                [identifiers addObject:request.identifier];
        }
        [center removePendingNotificationRequestsWithIdentifiers:identifiers];
        dispatch_group_leave(group);
    }];
    dispatch_group_enter(group);
    [center getDeliveredNotificationsWithCompletionHandler:^(NSArray<UNNotification *> *notifications) {
        NSMutableArray<NSString *> *identifiers = [NSMutableArray array];
        for (UNNotification *notification in notifications) {
            if (!app_owned(notification.request.identifier))
                [identifiers addObject:notification.request.identifier];
        }
        [center removeDeliveredNotificationsWithIdentifiers:identifiers];
        dispatch_group_leave(group);
    }];
    dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, 5 * (int64_t) NSEC_PER_SEC));
}

static void remove_notification(NSString *identifier) {
    UNUserNotificationCenter *center = UNUserNotificationCenter.currentNotificationCenter;
    [center removePendingNotificationRequestsWithIdentifiers:@[identifier]];
    [center removeDeliveredNotificationsWithIdentifiers:@[identifier]];
}

static void print_answer(int fd, NSDictionary *answer, bool json) {
    if (json) {
        NSMutableDictionary *shown = [answer mutableCopy];
        [shown removeObjectForKey:@"nonce"];
        guest_print_json(fd, shown);
        return;
    }
    if ([answer[@"kind"] isEqualToString:NotifyAnswerOption] || [answer[@"kind"] isEqualToString:NotifyAnswerReply])
        guest_printf(fd, "%s\n", [answer[@"value"] UTF8String]);
}

static NSString *const AnswerReplaced = @"replaced";

// Waits for the answer to the question with this id and nonce; returns it,
// {"kind": "replaced"} when another question took the id, or nil on timeout
// or cancel.
static NSDictionary *wait_for_answer(NSString *identifier, NSString *nonce, double seconds) {
    NSDate *deadline = seconds > 0 ? [NSDate dateWithTimeIntervalSinceNow:seconds] : NSDate.distantFuture;
    NSCondition *condition = answers();
    for (;;) {
        NSDictionary *answer = [store() answer:identifier nonce:nonce];
        if (answer != nil)
            return answer;
        if (![[store() question:identifier][@"nonce"] isEqual:nonce])
            return @{@"kind": AnswerReplaced, @"value": @""};
        if (guest_cancelled() || deadline.timeIntervalSinceNow <= 0)
            return nil;
        // The delegate signals the condition at once; the slow poll only
        // covers the guest-cancel check.
        [condition lock];
        [condition waitUntilDate:[[NSDate dateWithTimeIntervalSinceNow:ANSWER_POLL_SECONDS] earlierDate:deadline]];
        [condition unlock];
    }
}

static int finish_answer(NSString *identifier, NSString *nonce, NSDictionary *answer, struct notify_options *o,
        int stdout_fd, int stderr_fd, const char *name) {
    NSString *kind = answer[@"kind"];
    if ([kind isEqualToString:AnswerReplaced]) {
        guest_printf(stderr_fd, "%s: another question with the id %s replaced this one\n", name, identifier.UTF8String);
        return 1;
    }
    if (o->tap && [kind isEqualToString:NotifyAnswerOpen]) {
        [store() remove:identifier nonce:nonce];
        // A tap counts only once it brought Termios to the front: what the
        // program does next happens in front of the user.
        NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:TAP_FRONT_SECONDS];
        bool front = false;
        while (!(front = guest_foreground(0.5)) && !guest_cancelled() && deadline.timeIntervalSinceNow > 0)
            usleep(200 * 1000);
        if (!front) {
            if (!guest_cancelled())
                guest_printf(stderr_fd, "%s: the notification was opened, but Termios did not come to the front\n", name);
            return 1;
        }
        if (o->json)
            guest_print_json(stdout_fd, @{@"kind": @"tap", @"value": @""});
        return 0;
    }
    print_answer(stdout_fd, answer, o->json);
    [store() remove:identifier nonce:nonce];
    if ([kind isEqualToString:NotifyAnswerDismiss])
        guest_printf(stderr_fd, "%s: the notification was dismissed\n", name);
    else if ([kind isEqualToString:NotifyAnswerOpen])
        guest_printf(stderr_fd, "%s: the notification was opened without an answer\n", name);
    return [NotifyStore exitStatusForAnswer:answer];
}

static int collect(struct notify_options *o, int stdout_fd, int stderr_fd, const char *name) {
    NSString *identifier = guest_string(o->collect);
    if (![NotifyStore validIdentifier:identifier]) {
        guest_printf(stderr_fd, "%s: not a valid id: %s\n", name, o->collect);
        return GUEST_EXIT_USAGE;
    }
    NSString *nonce = [store() question:identifier][@"nonce"];
    if (nonce == nil) {
        guest_printf(stderr_fd, "%s: no question with id %s\n", name, o->collect);
        return GUEST_EXIT_USAGE;
    }
    NSDictionary *answer = [store() answer:identifier nonce:nonce];
    if (answer == nil && o->wait_given)
        answer = wait_for_answer(identifier, nonce, o->wait);
    if (answer == nil) {
        if (!guest_cancelled())
            guest_printf(stderr_fd, "%s: no answer yet\n", name);
        return GUEST_EXIT_TIMEOUT;
    }
    return finish_answer(identifier, nonce, answer, o, stdout_fd, stderr_fd, name);
}

static int list(int stdout_fd) {
    UNUserNotificationCenter *center = UNUserNotificationCenter.currentNotificationCenter;
    dispatch_semaphore_t pending_done = dispatch_semaphore_create(0);
    dispatch_semaphore_t delivered_done = dispatch_semaphore_create(0);
    __block NSArray<UNNotificationRequest *> *pending = @[];
    __block NSArray<UNNotification *> *delivered = @[];
    [center getPendingNotificationRequestsWithCompletionHandler:^(NSArray<UNNotificationRequest *> *requests) {
        pending = requests;
        dispatch_semaphore_signal(pending_done);
    }];
    [center getDeliveredNotificationsWithCompletionHandler:^(NSArray<UNNotification *> *notifications) {
        delivered = notifications;
        dispatch_semaphore_signal(delivered_done);
    }];
    if (!guest_wait(pending_done, SYSTEM_TIMEOUT_SECONDS) || !guest_wait(delivered_done, SYSTEM_TIMEOUT_SECONDS))
        return guest_cancelled() ? 1 : GUEST_EXIT_TIMEOUT;
    for (UNNotificationRequest *request in pending)
        guest_print_json(stdout_fd, @{@"id": request.identifier, @"state": @"pending",
                @"title": request.content.title ?: @"", @"body": request.content.body ?: @""});
    for (UNNotification *notification in delivered) {
        UNNotificationRequest *request = notification.request;
        NSMutableDictionary *line = [@{@"id": request.identifier, @"state": @"delivered",
                @"title": request.content.title ?: @"", @"body": request.content.body ?: @"",
                @"time": @(notification.date.timeIntervalSince1970)} mutableCopy];
        if (request.content.categoryIdentifier.length > 0)
            line[@"question"] = @YES;
        guest_print_json(stdout_fd, line);
    }
    return 0;
}

static NSString *progress_bar(const char *text, bool *valid) {
    double done = 0, total = 100;
    char *end = NULL;
    done = strtod(text, &end);
    *valid = end != text && done >= 0;
    if (*valid && *end == '/') {
        const char *rest = end + 1;
        total = strtod(rest, &end);
        *valid = end != rest && total > 0;
    } else if (*valid && *end == '%') {
        end++;
    }
    if (!*valid || *end != '\0') {
        *valid = false;
        return nil;
    }
    double fraction = done / total > 1 ? 1 : done / total;
    int filled = (int) (fraction * 20 + 0.5);
    NSMutableString *bar = [NSMutableString stringWithString:@"["];
    for (int i = 0; i < 20; i++)
        [bar appendString:i < filled ? @"#" : @"-"];
    [bar appendFormat:@"] %.0f%%", fraction * 100];
    return bar;
}

static void set_badge(long badge) {
    if (@available(iOS 16.0, *)) {
        [UNUserNotificationCenter.currentNotificationCenter setBadgeCount:badge withCompletionHandler:nil];
    } else {
        dispatch_async(dispatch_get_main_queue(), ^{
            UIApplication.sharedApplication.applicationIconBadgeNumber = badge;
        });
    }
}

static int notify_run(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    (void) stdin_fd;
    const char *name = guest_command_name(argv);
    if (guest_wants_help(argc, argv)) {
        print_help(stdout_fd, name);
        return 0;
    }
    struct notify_options o;
    int first = parse(argc, argv, &o, stderr_fd, name);
    if (first < 0)
        return usage(stderr_fd, name);
    @autoreleasepool {
        if (o.collect != NULL)
            return collect(&o, stdout_fd, stderr_fd, name);
        if (o.list)
            return list(stdout_fd);
        if (o.clear) {
            clear_notifications();
            return 0;
        }
        if (o.remove != NULL) {
            NSString *identifier = guest_string(o.remove);
            if (!app_owned(identifier))
                remove_notification(identifier);
            [store() remove:identifier nonce:nil];
            return 0;
        }

        NSMutableArray<NSString *> *words = [NSMutableArray array];
        for (int i = first; i < argc; i++)
            [words addObject:guest_string(argv[i])];
        NSString *body = [words componentsJoinedByString:@" "];
        bool asking = o.ask != NULL;
        if (asking)
            body = body.length > 0 ? [NSString stringWithFormat:@"%@\n%@", guest_string(o.ask), body] :
                    guest_string(o.ask);
        bool quiet = false;
        if (o.progress != NULL) {
            bool valid = false;
            NSString *bar = progress_bar(o.progress, &valid);
            if (!valid) {
                guest_printf(stderr_fd, "%s: --progress needs N, N%% or N/TOTAL: %s\n", name, o.progress);
                return GUEST_EXIT_USAGE;
            }
            body = body.length > 0 ? [NSString stringWithFormat:@"%@\n%@", body, bar] : bar;
            quiet = o.sound == NULL;
        }
        if (body.length == 0 && o.badge < 0)
            return usage(stderr_fd, name);
        if (asking && o.option_count == 0 && !o.reply && !o.tap) {
            guest_printf(stderr_fd, "%s: --ask needs at least one --option, --reply or --tap\n", name);
            return GUEST_EXIT_USAGE;
        }
        if (!asking && (o.option_count > 0 || o.reply || o.wait_given || o.tap)) {
            guest_printf(stderr_fd, "%s: --option, --reply, --tap and --wait need --ask\n", name);
            return GUEST_EXIT_USAGE;
        }
        if (o.image != NULL && body.length == 0) {
            guest_printf(stderr_fd, "%s: --image needs a message\n", name);
            return GUEST_EXIT_USAGE;
        }
        // The image is read before anything is asked or posted.
        NSData *image = nil;
        NSString *image_type = nil;
        if (o.image != NULL) {
            NSString *error = nil;
            image = guest_read_file(o.image, IMAGE_LIMIT, &error);
            if (image == nil) {
                guest_printf(stderr_fd, "%s: --image: %s\n", name, error.UTF8String);
                return GUEST_EXIT_USAGE;
            }
            NSString *type = guest_image_magic(image.bytes, image.length);
            if ([type isEqualToString:@"image/jpeg"])
                image_type = @"jpg";
            else if ([type isEqualToString:@"image/png"])
                image_type = @"png";
            else if ([type isEqualToString:@"image/gif"])
                image_type = @"gif";
            if (image_type == nil) {
                guest_printf(stderr_fd, "%s: --image takes a JPEG, PNG or GIF file\n", name);
                return GUEST_EXIT_USAGE;
            }
        }
        if (o.sound != NULL && strcmp(o.sound, "default") != 0 && strcmp(o.sound, "none") != 0) {
            guest_printf(stderr_fd, "%s: --sound is default or none\n", name);
            return GUEST_EXIT_USAGE;
        }
        if (o.sound != NULL && strcmp(o.sound, "none") == 0)
            quiet = true;
        if (o.level != NULL && strcmp(o.level, "active") != 0 && strcmp(o.level, "passive") != 0) {
            guest_printf(stderr_fd, "%s: --level is active or passive (time-sensitive needs an entitlement a free "
                    "developer account cannot have)\n", name);
            return GUEST_EXIT_USAGE;
        }
        NSString *identifier = o.identifier != NULL ? guest_string(o.identifier) :
                asking ? [@"ask-" stringByAppendingString:[NSUUID.UUID.UUIDString substringToIndex:8].lowercaseString] :
                NSUUID.UUID.UUIDString;
        if (app_owned(identifier)) {
            guest_printf(stderr_fd, "%s: the id %s is the app's own\n", name, identifier.UTF8String);
            return GUEST_EXIT_USAGE;
        }
        if (asking && ![NotifyStore validIdentifier:identifier]) {
            guest_printf(stderr_fd, "%s: a question id uses letters, digits, '.', '_' and '-': %s\n", name,
                    identifier.UTF8String);
            return GUEST_EXIT_USAGE;
        }
        // Identifies this question: answers to an earlier question with the
        // same id do not count for this one.
        NSString *nonce = [NotifyStore newNonce];

        // The dispatcher asked for notify; a question needs notify.ask.
        int status = asking ? guest_policy_check(stderr_fd, name, GUEST_CAP_NOTIFY_ASK, "", o.ask) : 0;
        if (status == 0)
            status = authorize(stderr_fd, name);
        if (status != 0)
            return status;
        if (o.badge >= 0)
            set_badge(o.badge);
        if (body.length == 0)
            return 0;

        UNMutableNotificationContent *content = [UNMutableNotificationContent new];
        content.title = guest_string(o.title);
        // A fixed subtitle marks the notification as coming from the guest;
        // a subtitle the program gives follows it.
        content.subtitle = o.subtitle != NULL ?
                [@"From a Linux program: " stringByAppendingString:guest_string(o.subtitle)] :
                @"From a Linux program";
        content.body = body;
        if (!quiet)
            content.sound = UNNotificationSound.defaultSound;
        if (o.group != NULL)
            content.threadIdentifier = guest_string(o.group);
        bool passive = o.level != NULL ? strcmp(o.level, "passive") == 0 : (o.progress != NULL && quiet);
        content.interruptionLevel = passive ? UNNotificationInterruptionLevelPassive :
                UNNotificationInterruptionLevelActive;
        NSMutableDictionary *info = [@{UserInfoQuiet: @(quiet)} mutableCopy];
        if (asking) {
            NSMutableArray<NSString *> *labels = [NSMutableArray array];
            for (int i = 0; i < o.option_count; i++)
                [labels addObject:guest_string(o.options[i])];
            bool authentication = !o.no_auth;
            NSMutableDictionary *category = [@{
                @"id": [NotifyStore categoryForOptions:labels reply:o.reply authentication:authentication],
                @"options": labels,
                @"reply": @(o.reply),
                @"auth": @(authentication),
            } mutableCopy];
            if (o.reply_label != NULL)
                category[@"reply_label"] = guest_string(o.reply_label);
            if (o.placeholder != NULL)
                category[@"placeholder"] = guest_string(o.placeholder);
            // A category is keyed by its buttons only; labels for the reply
            // field make their own category.
            if (o.reply_label != NULL || o.placeholder != NULL)
                category[@"id"] = [category[@"id"] stringByAppendingFormat:@".%lx",
                        (unsigned long) [NSString stringWithFormat:@"%@\n%@", category[@"reply_label"],
                        category[@"placeholder"]].hash];
            ensure_category(category);
            content.categoryIdentifier = category[@"id"];
            info[UserInfoID] = identifier;
            info[UserInfoOptions] = labels;
            info[UserInfoNonce] = nonce;
            NSError *error = nil;
            if (![store() recordQuestion:identifier nonce:nonce options:labels reply:o.reply
                    category:category[@"id"] error:&error]) {
                guest_printf(stderr_fd, "%s: cannot record the question: %s\n", name, error.localizedDescription.UTF8String);
                return 1;
            }
        }
        content.userInfo = info;
        NSURL *copy = nil;
        if (image != nil) {
            // iOS moves the file into its own store when the notification is
            // added; the copy is removed after that if it is still there.
            copy = [NSURL fileURLWithPath:[NSTemporaryDirectory() stringByAppendingPathComponent:
                    [NSString stringWithFormat:@"termios-notify-%@.%@", NSUUID.UUID.UUIDString, image_type]]];
            NSError *error = nil;
            UNNotificationAttachment *attachment = nil;
            if ([image writeToURL:copy options:NSDataWritingAtomic error:&error])
                attachment = [UNNotificationAttachment attachmentWithIdentifier:@"image" URL:copy options:nil
                        error:&error];
            if (attachment == nil) {
                [NSFileManager.defaultManager removeItemAtURL:copy error:nil];
                if (asking)
                    [store() remove:identifier nonce:nonce];
                guest_printf(stderr_fd, "%s: --image: %s\n", name,
                        (error.localizedDescription ?: @"iOS did not take the image").UTF8String);
                return 1;
            }
            content.attachments = @[attachment];
        }
        status = post([UNNotificationRequest requestWithIdentifier:identifier content:content trigger:nil],
                stderr_fd, name);
        if (copy != nil)
            [NSFileManager.defaultManager removeItemAtURL:copy error:nil];
        if (status != 0 || !asking)
            return status;
        if (!o.wait_given) {
            guest_printf(stdout_fd, "%s\n", identifier.UTF8String);
            return 0;
        }
        // A question that waits for a set time counts as a busy job, so the
        // keep-alive holds the app while the answer is outstanding. One that
        // waits without a limit (--wait 0), or for a tap (--tap), holds
        // nothing: it could hold the app for hours. Its answer needs no
        // running app: a tap brings Termios to the front, and iOS starts a
        // suspended Termios to deliver a button or a reply, which the store
        // keeps for the waiting command when it runs again.
        long job = 0;
        if (o.wait > 0 && !o.tap)
            job = keepalive_busy_begin([@"question " stringByAppendingString:identifier], 0, false, o.wait + 5);
        NSDictionary *answer = wait_for_answer(identifier, nonce, o.wait);
        if (job != 0)
            keepalive_busy_end(job, -1, false);
        if (answer == nil) {
            // The asker gave up: take its question off the lock screen,
            // unless a newer question took the id meanwhile.
            if ([[store() question:identifier][@"nonce"] isEqual:nonce])
                remove_notification(identifier);
            [store() remove:identifier nonce:nonce];
            if (!guest_cancelled())
                guest_printf(stderr_fd, "%s: no answer within %.0f s\n", name, o.wait);
            return GUEST_EXIT_TIMEOUT;
        }
        return finish_answer(identifier, nonce, answer, &o, stdout_fd, stderr_fd, name);
    }
}

// --- The sessions screen ---

static void pending_questions(void (^completion)(NSArray<NSDictionary *> *questions)) {
    NSArray<NSDictionary *> *questions = [store() unansweredQuestions:20];
    if (questions.count == 0) {
        dispatch_async(dispatch_get_main_queue(), ^{
            completion(@[]);
        });
        return;
    }
    [UNUserNotificationCenter.currentNotificationCenter getDeliveredNotificationsWithCompletionHandler:
            ^(NSArray<UNNotification *> *delivered) {
        NSMutableDictionary<NSString *, UNNotificationContent *> *shown = [NSMutableDictionary dictionary];
        for (UNNotification *notification in delivered) {
            NSString *nonce = notification.request.content.userInfo[UserInfoNonce];
            if ([nonce isKindOfClass:NSString.class])
                shown[nonce] = notification.request.content;
        }
        NSMutableArray<NSDictionary *> *list = [NSMutableArray array];
        for (NSDictionary *question in questions) {
            NSMutableDictionary *entry = [question mutableCopy];
            UNNotificationContent *content = shown[question[@"nonce"]];
            if (content != nil) {
                entry[@"title"] = content.title ?: @"";
                entry[@"body"] = content.body ?: @"";
            }
            [list addObject:entry];
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            completion(list);
        });
    }];
}

void guest_notify_pending(void (^completion)(NSArray<NSDictionary *> *questions)) {
    // The question files are read off the main thread, one read at a time.
    // A list that waits for the delivered notifications can still arrive
    // after a later one, so each request is numbered and a list older than
    // the last one handed over is dropped.
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    static uint64_t asked;     // on queue
    static uint64_t delivered; // on the main queue
    dispatch_once(&once, ^{
        queue = dispatch_queue_create("termios.notify.pending",
                dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
    });
    dispatch_async(queue, ^{
        uint64_t number = ++asked;
        pending_questions(^(NSArray<NSDictionary *> *questions) {
            if (number < delivered)
                return;
            delivered = number;
            completion(questions);
        });
    });
}

bool guest_notify_answer(NSString *identifier, NSString *nonce, NSString *kind, NSString *value) {
    if (!record_first_answer(identifier, nonce, kind, value))
        return false;
    journal_event(@"notify-answer", [NSString stringWithFormat:@"%@ %@ (sessions screen)", identifier, kind]);
    remove_notification(identifier);
    NSCondition *condition = answers();
    [condition lock];
    [condition broadcast];
    [condition unlock];
    return true;
}

int notify_command_main(int argc, char **argv, int stdin_fd, int stdout_fd, int stderr_fd) {
    return notify_run(argc, argv, stdin_fd, stdout_fd, stderr_fd);
}

#endif
