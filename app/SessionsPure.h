// The sessions dashboard's pure part: reading what the guest's status
// commands print, cleaning text that comes from the guest for display, and
// the report of termios sessions (JSON and a short table). Foundation only,
// so tests/guest-commands/unit.m runs it off the device. See docs/SESSIONS.md.

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

#define SESSIONS_FORMAT @"termios-sessions/1"
#define SESSIONS_SOURCES_HEADER "termios-sessions-sources/1\n"
// The most a source's output may hold; longer output is refused whole.
#define SESSIONS_SOURCE_LIMIT ((NSUInteger) 1 << 20)
// The most rows taken from one source.
#define SESSIONS_ROW_LIMIT 200

// Lengths, in characters, that guest text is cut to.
#define SESSIONS_NAME_CHARS 64
#define SESSIONS_TITLE_CHARS 80
#define SESSIONS_PATH_CHARS 160
#define SESSIONS_COMMAND_CHARS 200
#define SESSIONS_LINE_CHARS 200

// Text from the guest, made safe to show: anything but a string is empty;
// control characters, bidirectional controls, other invisible format
// characters and line or paragraph separators each become U+FFFD, so a
// program cannot hide text, reorder a line or start a new one; at most
// limit characters (composed sequences are never split), with "…" where
// text was cut. A path keeps its end when it is cut.
NSString *sessions_clean_text(id _Nullable value, NSUInteger limit);
NSString *sessions_clean_path(id _Nullable value, NSUInteger limit);
// Whether text has a character sessions_clean_text replaces.
BOOL sessions_text_has_hidden(NSString *text);
// The text between FIRST STRONG ISOLATE and POP DIRECTIONAL ISOLATE, for
// guest text placed inside the app's own sentences: its direction cannot
// spill into the words around it.
NSString *sessions_isolate(NSString *text);

// A kept program's name as termios keep takes it: letters, digits, '_' and
// '-', 1 to 64 characters, not starting with '-' or '_'.
BOOL sessions_valid_keep_name(id _Nullable value);
// A job ID as the job spool takes it: [A-Za-z0-9][A-Za-z0-9._-]{0,63}.
BOOL sessions_valid_job_id(id _Nullable value);

// The input of termios-sessions --sources -: the header line, then for each
// source a line "NAME STATUS OUT-BYTES ERR-BYTES" followed by that many
// bytes of its output and of its error output. STATUS is the exit status
// or "timeout". Returns NAME -> {"status": NSString, "output": NSData,
// "error": NSData}; nil, with *problem, when the framing is broken.
NSDictionary<NSString *, NSDictionary *> *_Nullable sessions_parse_sources(NSData *data,
        NSString *_Nullable *_Nullable problem);

// Rows from termios keep list --json and termios job list --json, checked
// and cleaned: entries of the wrong shape are left out. nil, with *problem,
// when the output is not a JSON array.
NSArray<NSDictionary *> *_Nullable sessions_kept_rows(NSData *json, NSString *_Nullable *_Nullable problem);
NSArray<NSDictionary *> *_Nullable sessions_job_rows(NSData *json, NSString *_Nullable *_Nullable problem);
// The same for the arrays already parsed; anything but an array gives none.
NSArray<NSDictionary *> *sessions_kept_list(id _Nullable list);
NSArray<NSDictionary *> *sessions_job_list(id _Nullable list);
// Busy jobs as the keep-alive lists them, and the app's terminal sessions
// (see SessionsDashboard.m for the fields), checked and cleaned.
NSArray<NSDictionary *> *sessions_busy_rows(id _Nullable busy);
NSArray<NSDictionary *> *sessions_session_rows(id _Nullable sessions);

// One source's rows and state for the report: {"state": "ok" | "timeout" |
// "missing" | "failed" | "invalid" | "absent", "detail": text} and the rows
// through *rows. kind is "keep" or "jobs". frame may be nil (not run).
NSDictionary *sessions_source_result(NSString *kind, NSDictionary *_Nullable frame,
        NSArray<NSDictionary *> *_Nonnull *_Nonnull rows);

// The report termios sessions --json prints.
NSDictionary *sessions_report(NSArray *sessions, NSArray *busy, NSDictionary<NSString *, NSDictionary *> *sources,
        NSTimeInterval now);
// A report as termios sessions --json printed it, read back with every row
// checked and cleaned again (the app's screen reads it from a guest
// command, which a guest program could have replaced). nil, with *problem,
// when it is not one.
NSDictionary *_Nullable sessions_parse_report(NSData *json, NSString *_Nullable *_Nullable problem);
// The report as a short table for people.
NSString *sessions_table(NSDictionary *report);

// "now", "42 s", "5 min", "3 h", "2 d".
NSString *sessions_age_text(double seconds);
// The last count lines of text, each cleaned and cut to width characters;
// blank lines at the end are skipped.
NSArray<NSString *> *sessions_last_lines(NSString *text, NSUInteger count, NSUInteger width);

NS_ASSUME_NONNULL_END
