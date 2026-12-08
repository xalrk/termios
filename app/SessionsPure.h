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
// The longest question of a kept program that waits for you (termios keep
// waiting).
#define SESSIONS_WAITING_CHARS 200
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

// --- The widgets' snapshot (docs/WIDGETS.md) ---
//
// The file the app writes into the app group's container for the widget
// extension: per kept program its name, state, whether a terminal is
// attached, the time of its last output, whether it waits for you (termios
// keep waiting; its question only when the setting is on) and, only when
// the setting is on, the last lines it shows. Everything in it is guest-chosen text that has
// been checked or cleaned here; the extension checks it again on reading.

#define WIDGET_SNAPSHOT_FORMAT @"termios-widgets/1"
#define WIDGET_SNAPSHOT_SESSIONS 12      // most programs in the file
#define WIDGET_SNAPSHOT_LINES 12         // most lines of one program
#define WIDGET_SNAPSHOT_LINE_CHARS 60    // most characters of one line
#define WIDGET_SNAPSHOT_BYTES ((NSUInteger) 16 << 10)
#define WIDGET_SNAPSHOT_MARKS 4          // most combining marks on one character

// One line of screen text for a widget: escape sequences, control and
// bidirectional characters and other invisible format characters removed
// (not replaced), tabs as spaces, trailing spaces dropped, at most limit
// characters (composed sequences are never split) with at most
// WIDGET_SNAPSHOT_MARKS combining marks each. Leading spaces stay.
NSString *widget_snapshot_clean_line(NSString *line, NSUInteger limit);
// The last count lines of what termios keep screen printed, each cleaned;
// blank lines at the end are skipped.
NSArray<NSString *> *widget_snapshot_lines(NSString *_Nullable screen, NSUInteger count);
// The snapshot for kept-program rows as sessions_kept_list makes them.
// screens maps a name to the text termios keep screen printed for it; it is
// used only with text YES and only for a running program. generated is
// seconds since 1970. Only the first row of a name is used. The JSON form is
// at most WIDGET_SNAPSHOT_BYTES: lines are dropped, last program first, then
// the questions of programs waiting for you, until
// it fits.
NSDictionary *widget_snapshot(NSArray<NSDictionary *> *kept, NSDictionary<NSString *, NSString *> *_Nullable screens,
        BOOL text, NSTimeInterval generated);
// The same snapshot with every running program marked stopped: what is true
// once the app, and with it the guest, has ended.
NSDictionary *widget_snapshot_stopped(NSDictionary *snapshot, NSTimeInterval generated);
// The same snapshot with the text setting off: no screen lines and no
// questions of programs that wait for you; the waiting marks stay.
NSDictionary *widget_snapshot_without_text(NSDictionary *snapshot);
// Its file content: JSON with sorted keys.
NSData *widget_snapshot_data(NSDictionary *snapshot);
// Whether two snapshots draw the same widgets: the snapshot's time and the
// programs' last output times are not compared.
BOOL widget_snapshot_same(NSDictionary *_Nullable a, NSDictionary *_Nullable b);
// A snapshot read back from its file, with every field checked as the writer
// makes it (format, names, states, flags, times, lines and their bounds), or
// nil when anything differs.
NSDictionary *_Nullable widget_snapshot_checked(id _Nullable object);

NS_ASSUME_NONNULL_END
