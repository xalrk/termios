//
//  TerminalSessions.h
//
//  Several terminal sessions in one window: each is a login shell on its own
//  pty with its own Terminal (and web view), and keeps running while another
//  is shown. TerminalViewController owns the list; this file has the session
//  model and the two ways to switch: a tab strip and a sheet with previews.
//

#import <UIKit/UIKit.h>
#import "Terminal.h"

NS_ASSUME_NONNULL_BEGIN

@interface TerminalSession : NSObject

- (instancetype)initWithTerminal:(Terminal *)terminal pid:(int)pid number:(NSUInteger)number;

// Stable for the life of the session; names its saved screen.
@property (readonly) NSString *identifier;
@property (readonly) Terminal *terminal;
@property (readonly) int pid;
// 1, 2, 3... in creation order, for the default title.
@property (readonly) NSUInteger number;
// Set by the user; wins over the program's title.
@property (nullable, copy) NSString *customTitle;
// A program's title from the previous run, shown until it sets a new one.
@property (nullable, copy) NSString *restoredTitle;
// The directory it was restored in, until its shell reports one.
@property (nullable, copy) NSString *restoredDirectory;
@property (readonly) NSString *displayTitle;
// Its first process has exited, also when no window was there to notice.
@property (readonly) BOOL ended;
// systemUptime when it started.
@property (readonly) NSTimeInterval startUptime;
// It ended right after its start and only shows its screen now.
@property BOOL startFailed;
// It runs the plain shell in place of the launch command.
@property BOOL plainShell;
// The terminal's outputCount when its screen was last saved.
@property NSUInteger savedOutputCount;
// Why the session wants a look ("rang the bell"), while it was not on
// screen; cleared when it is shown.
@property (nullable, copy) NSString *attentionReason;
@property (nullable) NSDate *lastBellNotification;
// One line for the session list: progress, prompt state, attention and
// time since the last output.
@property (readonly) NSString *statusLine;

@end

// The groups of sessions of all windows, so a window that is reconnected in
// the same process (iPad) gets its sessions back.
@interface TerminalSessionRegistry : NSObject
// window is the persistent identifier of the window's scene session.
+ (void)registerGroup:(NSMutableArray<TerminalSession *> *)group window:(nullable NSString *)window;
+ (void)unregisterGroup:(NSMutableArray<TerminalSession *> *)group;
+ (nullable NSMutableArray<TerminalSession *> *)groupContainingTerminalUUID:(NSUUID *)uuid;
+ (nullable NSMutableArray<TerminalSession *> *)groupForWindow:(nullable NSString *)window;
// A window was discarded: hangs up every session of its group (as closing
// a session does), forgets the group, and deletes its saved screens. Without
// a group, only the terminal with that UUID.
+ (void)endWindow:(NSString *)window terminalUUID:(nullable NSUUID *)uuid;
// Every session of every window, in window order.
+ (NSArray<TerminalSession *> *)allSessions;
@end

@class TerminalSessionStrip;

@protocol TerminalSessionsDelegate <NSObject>
- (void)selectSession:(TerminalSession *)session;
- (void)closeSession:(TerminalSession *)session;
- (void)renameSession:(TerminalSession *)session;
- (void)addSession;
- (void)addSessionHere;
- (void)showSessionList;
@optional
// For the sessions screen (SessionsDashboard.m): this window's sessions and
// the one shown, closing without asking (the screen asked), and a new
// session that runs a command first.
- (NSArray<TerminalSession *> *)currentSessions;
- (nullable TerminalSession *)currentActiveSession;
- (void)closeSessionWithoutAsking:(TerminalSession *)session;
- (BOOL)openSessionRunningCommand:(NSString *)command inDirectory:(nullable NSString *)directory;
@end

// Compact tabs above the terminal, shown when there is more than one session.
@interface TerminalSessionStrip : UIView
@property (weak, nullable) id<TerminalSessionsDelegate> delegate;
// Fills the active tab, at accentFillAlpha; without it, the tint.
@property (nonatomic, nullable) UIColor *accentColor;
@property (nonatomic) CGFloat accentFillAlpha;
- (void)showSessions:(NSArray<TerminalSession *> *)sessions active:(nullable TerminalSession *)active;
@end

// A sheet listing the sessions with their title and last line of output.
@interface TerminalSessionListViewController : UITableViewController
- (instancetype)initWithSessions:(NSArray<TerminalSession *> *)sessions
                          active:(nullable TerminalSession *)active
                        delegate:(id<TerminalSessionsDelegate>)delegate;
@end

NS_ASSUME_NONNULL_END
