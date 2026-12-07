//
//  SceneDelegate.m
//  iSH
//
//  Created by Theodore Dubois on 10/26/19.
//

#import "SceneDelegate.h"
#import "AboutViewController.h"
#import "InboundFiles.h"
#import "KeptWidgets.h"
#import "TerminalSessions.h"
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
#import "GuestCommands.h"
#endif
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
#import "Roots.h"
#import "RootSetupViewController.h"
#endif

TerminalViewController *currentTerminalViewController = NULL;

@interface SceneDelegate ()

@property NSString *terminalUUID;

@end

static NSString *const TerminalUUID = @"TerminalUUID";

// Home Screen quick actions (long-press on the icon). Each opens a screen and
// runs no command, so neither needs a permission.
static NSString *const QuickActionNewSession = @"app.termios.quick-action.new-session";
static NSString *const QuickActionSessions = @"app.termios.quick-action.sessions";

static void install_quick_actions(void) {
    UIApplicationShortcutItem *newSession = [[UIApplicationShortcutItem alloc]
            initWithType:QuickActionNewSession localizedTitle:@"New Session" localizedSubtitle:nil
                    icon:[UIApplicationShortcutIcon iconWithType:UIApplicationShortcutIconTypeAdd] userInfo:nil];
    UIApplicationShortcutItem *sessions = [[UIApplicationShortcutItem alloc]
            initWithType:QuickActionSessions localizedTitle:@"Sessions" localizedSubtitle:nil
                    icon:[UIApplicationShortcutIcon iconWithSystemImageName:@"rectangle.stack"] userInfo:nil];
    UIApplication.sharedApplication.shortcutItems = @[newSession, sessions];
}

// After a launch for New Session: the window's only session is the one the
// launch opened, not a screen brought back from the previous run.
static BOOL only_fresh_session(TerminalViewController *vc) {
    id<TerminalSessionsDelegate> delegate = (id<TerminalSessionsDelegate>) vc;
    if (![delegate respondsToSelector:@selector(currentSessions)])
        return NO;
    NSArray<TerminalSession *> *sessions = [delegate currentSessions];
    return sessions.count == 1 && sessions[0].restoredTitle == nil && sessions[0].customTitle == nil;
}

// launching: the action launched the app, which has just opened its window.
static BOOL perform_quick_action(UIApplicationShortcutItem *item, UIViewController *root, BOOL launching) {
    if (![root isKindOfClass:TerminalViewController.class])
        return NO; // recovery mode, or no Linux file system
    TerminalViewController *vc = (TerminalViewController *) root;
    if ([item.type isEqualToString:QuickActionNewSession]) {
        dispatch_async(dispatch_get_main_queue(), ^{
            if (launching && only_fresh_session(vc))
                return;
            if ([vc conformsToProtocol:@protocol(TerminalSessionsDelegate)])
                [(id<TerminalSessionsDelegate>) vc addSession];
        });
        return YES;
    }
    if ([item.type isEqualToString:QuickActionSessions]) {
        // The sessions screen with its dashboard, once the window is up, as
        // a widget's link opens it.
        if (!kept_widgets_handle_url([NSURL URLWithString:@"termios://kept"], vc)) {
            dispatch_async(dispatch_get_main_queue(), ^{
                [vc showKeptProgramNamed:nil];
            });
        }
        return YES;
    }
    return NO;
}

@implementation SceneDelegate

- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)connectionOptions {
    if ([NSUserDefaults.standardUserDefaults boolForKey:@"recovery"]) {
        UINavigationController *vc = [[UIStoryboard storyboardWithName:@"About" bundle:nil] instantiateInitialViewController];
        AboutViewController *avc = (AboutViewController *) vc.topViewController;
        avc.recoveryMode = YES;
        self.window.rootViewController = vc;
        return;
    }
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
    // No Linux file system: what failed and Try Again, instead of a
    // terminal that could not boot.
    if (Roots.instance.startupFailure != nil) {
        self.window.rootViewController = [[UINavigationController alloc]
                initWithRootViewController:[RootSetupViewController new]];
        return;
    }
#endif

#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
    // A callback can arrive while the scene is being (re)connected.
    for (UIOpenURLContext *context in connectionOptions.URLContexts)
        guest_commands_handle_url(context.URL);
#endif

    TerminalViewController *vc = (TerminalViewController *) self.window.rootViewController;
    vc.sceneSession = session;
    if (session.stateRestorationActivity == nil) {
        [vc startNewSession];
    } else {
        self.terminalUUID = session.stateRestorationActivity.userInfo[TerminalUUID];
        [vc reconnectSessionFromTerminalUUID:
         [[NSUUID alloc] initWithUUIDString:self.terminalUUID]];
    }
    for (UIOpenURLContext *context in connectionOptions.URLContexts)
        kept_widgets_handle_url(context.URL, vc);
    inbound_files_scene_connected(scene, connectionOptions.URLContexts);
    install_quick_actions();
    if (connectionOptions.shortcutItem != nil)
        perform_quick_action(connectionOptions.shortcutItem, vc, YES);
}

- (void)windowScene:(UIWindowScene *)windowScene performActionForShortcutItem:(UIApplicationShortcutItem *)shortcutItem
        completionHandler:(void (^)(BOOL))completionHandler {
    completionHandler(perform_quick_action(shortcutItem, self.window.rootViewController, NO));
}

- (NSUserActivity *)stateRestorationActivityForScene:(UIScene *)scene {
    NSUserActivity *activity = [[NSUserActivity alloc] initWithActivityType:@"app.ish.scene"];
    TerminalViewController *vc = (TerminalViewController *) self.window.rootViewController;
    if ([vc isKindOfClass:TerminalViewController.class]) {
        self.terminalUUID = vc.sessionTerminalUUID.UUIDString;
        if (self.terminalUUID != nil) {
            [activity addUserInfoEntriesFromDictionary:@{TerminalUUID: self.terminalUUID}];
        }
    }
    return activity;
}

- (void)scene:(UIScene *)scene openURLContexts:(NSSet<UIOpenURLContext *> *)URLContexts {
#if defined(GUEST_ARM64) && !defined(ISH_AOT_BOOTSTRAP) && !ISH_LINUX
    for (UIOpenURLContext *context in URLContexts)
        guest_commands_handle_url(context.URL);
#endif
    for (UIOpenURLContext *context in URLContexts)
        kept_widgets_handle_url(context.URL, self.window.rootViewController);
    inbound_files_open_url_contexts(URLContexts);
}

- (void)sceneDidBecomeActive:(UIScene *)scene {
    TerminalViewController *terminalViewController = (TerminalViewController *) self.window.rootViewController;;
    currentTerminalViewController = terminalViewController;
}

- (void)sceneWillResignActive:(UIScene *)scene {
    TerminalViewController *terminalViewController = (TerminalViewController *) self.window.rootViewController;

    if (currentTerminalViewController == terminalViewController) {
        currentTerminalViewController = NULL;
    }
}

@end
