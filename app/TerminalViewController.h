//
//  ViewController.h
//  iSH
//
//  Created by Theodore Dubois on 10/17/17.
//

#import <UIKit/UIKit.h>
#import "Terminal.h"

@interface TerminalViewController : UIViewController

@property (nonatomic) Terminal *terminal;

- (void)startNewSession;
- (void)reconnectSessionFromTerminalUUID:(NSUUID *)uuid;
// Opens a session whose login shell first runs command with sh, in directory
// when it is not nil, and shows it. NO when the window holds the most
// sessions it can or the session could not start.
- (BOOL)openSessionRunningCommand:(NSString *)command inDirectory:(NSString *)directory;
@property (readonly) NSUUID *sessionTerminalUUID; // 0 means invalid
// The sessions screen with its dashboard, scrolled to the kept program name
// when it is not nil (a widget's link). Shows; never starts or types.
- (void)showKeptProgramNamed:(NSString *)name;
@property (nonatomic) UISceneSession *sceneSession API_AVAILABLE(ios(13.0));
// For a window that is gone for good (its scene session's identifier).
+ (void)removeSavedScreensForWindow:(NSString *)identifier;

@end

extern struct tty_driver ios_tty_driver;
