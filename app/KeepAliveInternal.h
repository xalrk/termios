#ifndef KEEPALIVE_INTERNAL_H
#define KEEPALIVE_INTERNAL_H

// Shared between KeepAlive.m, KeepAliveAudio.m, SessionJournal.m,
// GuestNotify.m and the sessions screen (SessionsDashboard.m). Not for other
// files.

#import <Foundation/Foundation.h>
#include <stdbool.h>

// Runs the block on the main thread and waits; runs it directly on main.
void keepalive_on_main(dispatch_block_t block);

// --- Busy jobs (KeepAlive.m) ---

// Marks work in progress; the keep-alive holds the app while any job is busy.
// pid, when not 0, is a guest process whose exit ends the job; notify: post a
// completion notification when the job ends that way or by its deadline;
// max_seconds (0: no limit) ends a forgotten job. Any thread.
long keepalive_busy_begin(NSString *label, int pid, bool notify, double max_seconds);
// Ends a job; status is its exit status or -1 when unknown. With notify, posts
// a completion notification with the status and the duration. Any thread.
bool keepalive_busy_end(long job, int status, bool notify);
// Main thread. In the background, keeps the app running for about ten
// seconds, then while any job is busy, within the time iOS allows.
void keepalive_hold_briefly(NSString *reason);
// The keep-alive status, as termios keepalive status --json prints it
// ("mode", "held", "busy_jobs" and more). Main thread.
NSDictionary *keepalive_status(void);

// --- Session journal (SessionJournal.m) ---

// The app's private state directory (Library/Application Support/Termios/
// state); never reachable from the guest. Created on first use.
NSString *journal_state_directory(void);
// Device minors of the read-only /run/termios nodes (dynamic char devices).
#define JOURNAL_EXPORT_MINOR_BASE 32
// Registers the export devices and creates /run/termios with one read-only
// node per exported file. Call from -boot only (guest context).
void journal_install_exports(void);
// Sets the bytes an export node returns (for exports with no private copy).
void journal_export_set(NSString *name, NSData *data);
// Launch guard: counts launches that did not finish; true when more than
// limit in a row failed (the counter then starts again).
bool journal_launch_guard_begin(int limit);
void journal_launch_guard_end(void);
// Reads the previous run's journal, writes last-exit.json and starts a new
// journal. Call once at startup.
void journal_start(void);
// Records a field of the current run's journal (main thread) and writes it.
void journal_set(NSString *key, id value);
// Writes JSON atomically to NAME in the private state directory and updates
// the export of the same name.
void journal_write_json(NSString *name, NSDictionary *object);
// Appends "TIME EVENT DETAIL" to events.log and wakes `termios keepalive
// wait-event` waiters. Any thread.
void journal_event(NSString *event, NSString *detail);
// Waits up to seconds (0: no limit) for an event with a sequence number above
// after and returns the first such event still in memory (the last 256):
// {"version", "time", "launch", "seq", "event", "detail"}. Any thread;
// false on timeout or cancel.
bool journal_wait_event(unsigned long after, double seconds, NSDictionary **event, bool (*cancelled)(void));
// The event as one events.log line, without the newline.
NSString *journal_event_line(NSDictionary *event);
unsigned long journal_event_sequence(void);
// Identifies this run of the app in events: its start, in seconds since the epoch.
long journal_launch_id(void);
// The previous run's end, as written to last-exit.json.
NSDictionary *journal_last_exit(void);
// A short phrase saying how the previous run ended, such as "iOS closed the
// app while it was in the background"; nil when it was quit normally or
// nothing is known.
NSString *journal_previous_run_summary(void);
// Starts the gap detector; gaps go to gaps.log and become "resume" events.
void journal_start_gap_monitor(void);
// Context written next to each gap: set by the coordinator (any thread).
void journal_set_gap_context(NSString *context);
// MetricKit subscription (iOS 14+); payloads are saved under metrickit/.
void journal_start_metrickit(void);
// Memory: current values as a dictionary, and the monitor that writes
// memory.json and signals registered guest processes on pressure.
NSDictionary *journal_memory_status(void);
void journal_start_memory_monitor(void);
// Registers a guest process to get signal on memory pressure; 0 removes it.
// Returns false when the list is full.
// parent is the watched process's parent pid at registration: a later
// process reusing the pid under another parent is not signalled.
bool journal_memory_watch(int pid, int signal, int parent);
NSArray<NSDictionary *> *journal_memory_watchers(void);
// Forgets watchers whose process has exited (checked off the main thread).
void journal_memory_prune_watchers(void);
// Whether the process task leads (a task from pid_get_task) still runs:
// one of its threads has not begun to exit. With pids_lock held.
struct task;
bool journal_process_running_locked(struct task *task);
// Marks the run as ended cleanly.
void journal_clean_exit(void);

// --- Audio (KeepAliveAudio.m) ---

@interface KeepAliveAudio : NSObject
+ (instancetype)shared;
// Main thread. Starting from the background may fail; the state says so.
- (void)start;
- (void)stop;
@property (readonly) BOOL wanted;
@property (readonly) BOOL running;
@property (readonly, copy) NSString *state;     // one short phrase
@property (readonly) double lastRenderAge;      // seconds since the engine last pulled audio, or -1
@property (readonly) NSUInteger interruptions;
@property (readonly) NSUInteger restarts;
@end

// --- Notifications (GuestNotify.m) ---

// Sets the notification center delegate and re-registers categories. Call
// before application:didFinishLaunchingWithOptions: returns.
void guest_notify_launch(void);
// Posts a plain notification if permission was already given; never asks.
// quiet: no sound, passive interruption level. from_guest: the text came from
// a guest program (a job label), so the notification carries the subtitle
// "From a Linux program", as termios notify's do.
void guest_notify_post(NSString *identifier, NSString *title, NSString *body, bool quiet, bool from_guest);
// "authorized", "denied", "not determined", "provisional" or "unknown".
NSString *guest_notify_authorization(void);
// Questions of termios notify --ask that have no answer yet, oldest first,
// for the sessions screen: the fields NotifyStore -question: gives, and
// "title" and "body" from the notification while it is still shown.
// completion runs on the main thread.
void guest_notify_pending(void (^completion)(NSArray<NSDictionary *> *questions));
// Answers such a question as a button (NotifyAnswerOption, with its label)
// or the reply field (NotifyAnswerReply) of its notification would. false
// when it is no longer waiting. Any thread.
bool guest_notify_answer(NSString *identifier, NSString *nonce, NSString *kind, NSString *value);

#endif
