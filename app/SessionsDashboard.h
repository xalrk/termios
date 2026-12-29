// The sessions screen and termios-sessions, the app's part of termios
// sessions: terminal sessions, kept programs (termios keep), queued and
// running jobs (termios job), busy work and questions from programs, in one
// place. See docs/SESSIONS.md; the parts that need no app are in
// SessionsPure.m.

#import <UIKit/UIKit.h>

@protocol TerminalSessionsDelegate;

NS_ASSUME_NONNULL_BEGIN

// termios-sessions (registered by GuestCommands.m). The guest side of
// termios sessions (app/TermiosDispatch.h) runs termios keep and termios job
// and hands their output to it with --sources -; it adds the terminal
// sessions and busy jobs and prints the report. Read-only.
int guest_sessions_main(int argc, char *_Nonnull *_Nonnull argv, int stdin_fd, int stdout_fd, int stderr_fd);

// Reached from the session list. Refreshes while it is shown; every action
// needs a tap, and the destructive ones a confirmation.
@interface SessionsDashboardViewController : UITableViewController
- (instancetype)initWithDelegate:(nullable id<TerminalSessionsDelegate>)delegate;
// A kept program to scroll to once the guest's list has it (a widget's link).
@property (nonatomic, copy, nullable) NSString *highlightKept;
@end

NS_ASSUME_NONNULL_END
