#ifndef GUEST_PURE_H
#define GUEST_PURE_H

// Pure helpers for the guest commands (see GuestPure.m).

#import <Foundation/Foundation.h>
#include <stdbool.h>

// The command's name, from argv[0].
const char *guest_command_name(char **argv);
// True when argv[1] is -h; the caller prints its usage to stdout and exits 0.
bool guest_wants_help(int argc, char **argv);
// Guest arguments need not be UTF-8; never returns nil.
NSString *guest_string(const char *argument);
// Parses single-letter options anywhere among the arguments ("-t TITLE" before
// or after positional arguments); "--" ends the options. spec lists the
// letters, a ':' after a letter meaning it takes a value. handler returns
// false to reject a value. Positional arguments are stored in positional,
// which must hold argc entries. Returns their number, or -1 for a usage error.
typedef bool (^guest_option_handler)(char option, const char *value);
int guest_parse_options(int argc, char **argv, const char *spec, guest_option_handler handler, char **positional);
// Long options for a command parsed with guest_parse_options: "--NAME"
// becomes the table entry's short flag ("-j"), and "--NAME=VALUE" the flag
// and VALUE when the entry takes a value. The value of an option that takes
// one (a letter followed by ':' in spec, or a table entry with value) is
// copied unchanged, and so is everything after "--" and every other
// argument; an unknown or malformed long option stays, for
// guest_parse_options to refuse. out must hold 2 * argc + 1 entries (a NULL
// ends it); returns the new argc. The table ends with a NULL name.
struct guest_long_option {
    const char *name;
    const char *flag;
    bool value;
};
int guest_map_long_options(int argc, char **argv, const char *spec, const struct guest_long_option *table,
        char **out);
// Parses a positive number of seconds for -T style options.
bool guest_parse_timeout(const char *text, double *seconds);
// Parses a non-negative number of seconds; false if the text is not one.
bool guest_parse_seconds(const char *text, double *seconds);
// The URL policy shared by every path that opens a URL for the guest: http and
// https always; other schemes only when other_apps is true, and never the
// hard-denied ones (Shortcuts, installers, settings, Termios itself, file,
// javascript, data, blob, about), which are reachable only through their own
// commands. Returns nil when allowed, or the reason.
NSString *guest_url_refusal(NSURL *url, bool other_apps);
// Percent-encodes everything except unreserved characters, for query values
// that may contain '&', '=', '?' or whole URLs.
NSString *guest_query_value(NSString *value);
// Removes C0 and C1 control characters except newline and tab, and with
// bidi true also the bidirectional formatting characters; then shortens the
// text to at most limit characters (0 for no limit).
NSString *guest_clean_text(NSString *text, bool bidi, NSUInteger limit);
// For one field of a consent or confirmation prompt: controls, line breaks,
// tabs and bidirectional characters become spaces or go, runs of spaces
// collapse to one, and the text is shortened to limit characters (0: none).
NSString *guest_clean_line(NSString *text, NSUInteger limit);
// One JSON object with sorted keys and a trailing newline; an error object if
// the value cannot be encoded.
NSData *guest_json_line(NSDictionary *object);
// Loopback, private, link-local and local-only host names and addresses. A
// public name that resolves to such an address is not detected.
bool guest_local_host(NSString *host);
// What the app does with a guest path holding one of its managed files
// (scripts in /usr/local/bin and the like), decided from lstat and the first
// bytes: create it when absent; replace it only when it is a regular file of
// at most GUEST_MANAGED_READ_LIMIT bytes whose head carries the
// "Termios-managed" marker or the old placeholder text; otherwise leave it
// alone (a FIFO, device, directory, symlink, large file or a file of the
// user's own).
enum guest_managed_verdict { GUEST_MANAGED_CREATE, GUEST_MANAGED_REPLACE, GUEST_MANAGED_LEAVE };
#define GUEST_MANAGED_READ_LIMIT 65536
#define GUEST_MANAGED_HEAD 512
enum guest_managed_verdict guest_managed_decision(bool exists, bool regular, unsigned long long size,
        const char *head, size_t length);
// install-ipa: the Info.plist of the one app in a package read from fd (see
// GuestPure.m for what is refused), or nil with *error set.
NSDictionary *guest_package_info(int fd, NSString **folder, NSString **error);
// install-ipa's listener: 200 for an acceptable request, otherwise the HTTP
// status to answer with (400, 403, 404 or 405).
int guest_package_request(const char *request, size_t length, const char *host, const char *route);
// "WIDTHxHEIGHT", each 100 to 4096.
#define GUEST_VIEWPORT_MAX 1920
bool guest_parse_viewport(const char *text, int *width, int *height);
// key, code and keyCode for a key name (Enter, Tab, ArrowUp...) or a single
// character; nil when unknown.
NSDictionary *guest_key_event(NSString *name);

// termios shortcut [-i TEXT | -f FILE | -p] [-w SECONDS] [--] NAME. False
// for a usage error: no name, more than one name, more than one input, or a
// wait that is not a positive number of seconds.
struct guest_shortcut_args {
    const char *name;
    const char *text;   // -i
    const char *file;   // -f
    bool clipboard;     // -p
    double seconds;     // -w, or the default it is given
};
bool guest_shortcut_parse(int argc, char **argv, struct guest_shortcut_args *args);
// The documented shortcuts://x-callback-url/run-shortcut URL for a run, with
// x-success, x-cancel and x-error pointing at
// termios://x-callback/shortcut/IDENTIFIER/OUTCOME.
NSURL *guest_shortcut_url(NSString *name, NSString *input, bool clipboard, NSString *identifier);
// The first bytes of text's UTF-8, at most limit, never cutting a character;
// *cut says whether anything was left out.
NSString *guest_utf8_prefix(NSString *text, NSUInteger limit, bool *cut);

// termios secret set: stores a value without ever leaving the name without
// one. add adds a new Keychain item; update replaces the value of the
// existing one and is called only when add found it (errSecDuplicateItem).
// A failed add or update leaves an existing value as it was; nothing is
// deleted first. Returns the status of the last call.
int32_t guest_secret_store(int32_t (^add)(void), int32_t (^update)(void));
// The exit status for a Keychain status of guest_secret_store: 0 stored;
// GUEST_SECRET_EXIT_UNAVAILABLE when the Keychain cannot be written now (the
// phone is locked, or the item needs authentication that cannot be shown);
// 1 for any other failure.
#define GUEST_SECRET_EXIT_UNAVAILABLE 8
int guest_secret_exit_status(int32_t status);

// Copies iOS put in Documents/Inbox for an Open in that could not be
// imported. Documents is the shared folder, which the user, the Files app and
// guest programs also write, so the app deletes only copies it recorded
// itself, and only while each is still the item it recorded.
//
// The identity of an item (from lstat): @"inode", @"size" and @"modified"
// (seconds since 1970, with nanoseconds), all NSNumber.
// A record: @"name" (one path component in Documents/Inbox), @"recorded"
// (seconds since 1970) and the identity.
NSDictionary *guest_inbox_record(NSString *name, NSDictionary *identity, NSDate *now);
// Decides the sweep. current maps each recorded name to the identity of
// what is there now (absent: nothing). Returns the names to delete: records
// at least keep_seconds old whose item is unchanged. *keep receives the
// records to keep: younger ones whose item is unchanged. Records of items
// that are gone or changed, and malformed records, are dropped, and their
// items are never deleted.
NSArray<NSString *> *guest_inbox_expired(NSArray *records, NSDictionary<NSString *, NSDictionary *> *current,
        NSDate *now, NSTimeInterval keep_seconds, NSArray<NSDictionary *> **keep);

// --- Image conversion: termios pick, termios convert-image, shared photos ---

enum guest_image_format { GUEST_IMAGE_KEEP, GUEST_IMAGE_JPEG, GUEST_IMAGE_PNG };
struct guest_image_options {
    enum guest_image_format format;  // --jpeg, --png; KEEP writes the source's own format
    long max_edge;                   // --max-edge PIXELS; 0 keeps the size
    bool strip_location;             // --strip-location
};
#define GUEST_IMAGE_EDGE_MIN 16
#define GUEST_IMAGE_EDGE_MAX 16384
// JPEG (and HEIC, when kept) quality: visually close to the camera's own
// files at about half their size.
#define GUEST_IMAGE_QUALITY 0.85
// Takes the long options --jpeg, --png, --max-edge PIXELS (or
// --max-edge=PIXELS) and --strip-location out of argv, up to "--", and
// leaves the other arguments in order; the value of a short option that
// takes one in spec (as guest_parse_options reads it) is never taken.
// Returns the new argc, or -1 with *error set: --jpeg with --png, or a
// missing or bad PIXELS.
int guest_image_take_options(int argc, char **argv, const char *spec, struct guest_image_options *options,
        NSString **error);
// Whether the options change a file at all.
bool guest_image_options_active(const struct guest_image_options *options);
// The size that fits width x height in max_edge on its longer side; never
// larger than the original, each side at least 1, rounded.
void guest_image_scaled_size(double width, double height, long max_edge, double *out_width, double *out_height);
// The format a file name's extension names: .jpg and .jpeg JPEG, .png PNG,
// anything else KEEP. Case does not matter.
enum guest_image_format guest_image_format_for_name(NSString *name);
// name with the extension of format (".jpg" or ".png"); KEEP returns name.
// An empty name becomes "image".
NSString *guest_image_output_name(NSString *name, enum guest_image_format format);
// Whether termios quicklook shows a file of this name as its source text:
// web pages, SVG and web archives, which Quick Look would render as web
// content that can load remote resources (no permission prompt covers that).
// Case does not matter.
bool guest_quicklook_as_text(NSString *name);
// The metadata to write with a re-encoded image, from the source's
// properties (as CGImageSourceCopyPropertiesAtIndex gives them): only the
// listed camera and time fields of {Exif} and {TIFF}, the orientation set to
// 1 (the pixels are already upright), and {GPS} only when keep_location.
// Maker notes, IPTC, XMP, thumbnails and every other dictionary are left
// out. The keys are ImageIO's documented property names.
NSDictionary *guest_image_safe_properties(NSDictionary *properties, bool keep_location);

// --- termios dialog: date, time and counter values ---

// "YYYY-MM-DD", a real date of the Gregorian calendar from year 1 to 9999.
bool guest_dialog_parse_date(const char *text, int *year, int *month, int *day);
// "HH:MM" on the 24-hour clock.
bool guest_dialog_parse_time(const char *text, int *hour, int *minute);
// A whole number from -GUEST_DIALOG_COUNTER_LIMIT to the limit.
#define GUEST_DIALOG_COUNTER_LIMIT 1000000
bool guest_dialog_parse_integer(const char *text, long *value);
// "MIN,MAX" of such numbers, in either order (the smaller is the minimum).
bool guest_dialog_parse_range(const char *text, long *minimum, long *maximum);

// --- termios midi: MIDI 1.0 byte streams ---

// Bytes one command sends at most, and the longest message (a System
// Exclusive) the reader reports whole; a longer one is reported in parts.
#define GUEST_MIDI_SEND_MAX 32768
#define GUEST_MIDI_MESSAGE_MAX 4096
// The length of the message a status byte starts: 1 to 3, 0 for System
// Exclusive (F0, ended by F7), -1 for a byte that starts no message (a data
// byte, F7 alone, or the undefined F4, F5, F9 and FD).
int guest_midi_message_length(uint8_t status);
// Whether bytes are complete MIDI messages one after another: each starts
// with a status byte (no running status) and has its data bytes, and a
// System Exclusive ends with F7 and holds only data bytes. False with *error.
bool guest_midi_validate(const uint8_t *bytes, size_t length, const char **error);
// Hex bytes from arguments such as "90 3c 64", "903C64" or "0x90": spaces,
// commas and a 0x prefix on each byte group are allowed. Returns the number
// of bytes written to out, or -1 for text that is not whole hex bytes or
// more than capacity bytes.
int guest_midi_parse_hex(int count, char **arguments, uint8_t *out, size_t capacity);
// Reads a stream of incoming bytes as CoreMIDI delivers them and calls emit
// with each complete message: it follows running status, passes real-time
// bytes (F8 to FF) through where they appear, even inside another message,
// and drops stray data bytes. A System Exclusive longer than
// GUEST_MIDI_MESSAGE_MAX is emitted in parts, with partial set on all but
// the last.
struct guest_midi_reader {
    uint8_t running;
    uint8_t message[GUEST_MIDI_MESSAGE_MAX];
    size_t have, need;
    bool sysex;
};
void guest_midi_read(struct guest_midi_reader *reader, const uint8_t *bytes, size_t length,
        void (^emit)(const uint8_t *message, size_t length, bool partial));
// The message as JSON fields: type (note-on, note-off, poly-pressure,
// control-change, program-change, channel-pressure, pitch-bend, sysex,
// time-code, song-position, song-select, tune-request, clock, start,
// continue, stop, active-sensing, reset) with channel (1 to 16) and the
// values that type has, and bytes as lowercase hex separated by spaces.
NSDictionary *guest_midi_describe(const uint8_t *message, size_t length);
// The same as one line of text: "90 3c 64  note-on channel=1 note=60 velocity=100".
NSString *guest_midi_line(NSDictionary *description);
// Whether a CoreMIDI status says the app's client or port no longer reaches
// the MIDI server, as after the server restarted: kMIDIInvalidClient,
// kMIDIInvalidPort, kMIDINoCurrentSetup, kMIDIMessageSendErr (no
// communication with the server) or kMIDIServerStartErr. The client and port
// are then made again. Other errors (an unplugged instrument) are not.
bool guest_midi_server_gone(int32_t status);

// --- termios clipboard: types ---

// What a clipboard type names. Text: the generic "text", text/plain with or
// without a charset, and the X11 atoms UTF8_STRING, STRING, TEXT. Image: the
// generic "image" and image/png for reading (the image is always given as
// PNG); for writing, any image/ type (the bytes say which format it is).
enum guest_clip_kind { GUEST_CLIP_UNKNOWN, GUEST_CLIP_TEXT, GUEST_CLIP_IMAGE };
enum guest_clip_kind guest_clipboard_kind(const char *type, bool writing);
// The MIME types termios clipboard types prints for what the clipboard holds,
// most specific first: text/plain;charset=utf-8 and text/plain for text,
// image/png for an image.
NSArray<NSString *> *guest_clipboard_types(bool has_text, bool has_image);
// The image format of the first bytes of a file (PNG, JPEG, GIF, TIFF, BMP,
// WebP, HEIC/HEIF/AVIF) as a MIME type, or nil.
NSString *guest_image_magic(const unsigned char *bytes, size_t length);

// --- termios diff ---

// Text from bytes that need not be UTF-8: each maximal invalid subpart (as
// the WHATWG decoder counts them) becomes U+FFFD.
NSString *guest_utf8_lossy(NSData *data);
// JSON as UTF-8 to put inside an HTML data block: '<', '>', '&', U+2028 and
// U+2029 become \u escapes, so the text can neither end the block nor be
// read as markup. nil when the object cannot be encoded.
NSData *guest_json_for_html(id object);
// The page of the diff view, as UTF-8: a Content-Security-Policy that allows
// only the inline script and style carrying nonce (no network, images,
// frames or forms), the diff, truncated flag and theme as a JSON data block,
// then script (app/GuestDiffView.js), which must not contain "</script" or
// "<!--". nil when it does, or nonce is not base64 text. The template is
// tests/terminal/diff_page_template.html.
NSData *guest_diff_page(NSString *script, NSString *diff, bool truncated, NSDictionary *theme, NSString *nonce);

// --- Reading a stream with a stall limit (termios diff) ---

// How guest_read_stream ended.
enum guest_read_end { GUEST_READ_EOF, GUEST_READ_TRUNCATED, GUEST_READ_STALLED, GUEST_READ_CANCELLED };
// Reads a host descriptor to its end, keeping at most limit bytes (then
// stops: TRUNCATED). Stops when nothing arrives for stall_seconds (STALLED)
// or when cancelled, asked once a second, says so (CANCELLED). A read error
// ends it like end of file.
NSMutableData *guest_read_stream(int fd, size_t limit, int stall_seconds, bool (^cancelled)(void), enum guest_read_end *end);

// --- Output for a reader that may stop reading ---

// Pieces of output (whole lines, or chunks of a byte stream) waiting for the
// reader of a host descriptor, at most a limit of them (2 or more). Adding
// to a full queue drops the oldest piece not yet begun, so the newest are
// kept and a piece partly written is always finished: lines are never cut.
// flushNow never waits for the reader. Any thread; the methods lock.
#define GUEST_PENDING_CHUNK 512
@interface GuestPendingOutput : NSObject
- (instancetype)initWithLimit:(NSUInteger)limit;
// Queues a copy of data (empty data is ignored). Returns the number of
// pieces dropped to make room: 0 or 1.
- (NSUInteger)add:(NSData *)data;
// Writes what fd takes now: before each write of at most
// GUEST_PENDING_CHUNK bytes it polls with no timeout, and it stops when fd
// is not writable. False once fd has failed (its reader is gone, or an
// error); what waits is then discarded, and so is what is added later.
- (bool)flushNow:(int)fd;
// Writes everything that waits, waiting for the reader as
// guest_write_cancellable does. False on an error, or once cancelled (if not
// NULL) says so.
- (bool)flushAll:(int)fd cancelled:(bool (^)(void))cancelled;
@property (readonly) NSUInteger count;      // pieces waiting, the one begun included
@property (readonly) unsigned long dropped; // pieces dropped so far
@end

// Writes length bytes to fd, waiting for the reader as a blocking write
// does, but never inside write: it polls for room in slices of
// GUEST_WRITE_SLICE_MS and asks cancelled (if not NULL) before each slice,
// and writes at most GUEST_PENDING_CHUNK bytes once fd polls writable (a pipe
// then takes that many at once). So a cancelled command stops waiting for a
// reader that stopped reading. False on an error, or once cancelled says so.
#define GUEST_WRITE_SLICE_MS 100
bool guest_write_cancellable(int fd, const void *bytes, size_t length, bool (^cancelled)(void));
// A command's reply: written as guest_write_cancellable writes, but
// cancelled is asked only while fd has no room. What the reader takes is
// written also after the command was cancelled (a last line after Ctrl-C
// still arrives), and a reader that stopped reading holds the command only
// until it is cancelled. False on an error, or once given up.
bool guest_write_reply(int fd, const void *bytes, size_t length, bool (^cancelled)(void));
// The test guest_write_reply makes of cancelled, for flushAll of a
// GuestPendingOutput that ends a command: true once cancelled says so and
// fd has no room now.
bool (^guest_reply_cancelled(int fd, bool (^cancelled)(void)))(void);

// --- The image slots (GuestImage.m) ---

// One slot with a first-come, first-served line of at most
// GUEST_IMAGE_QUEUE_MAX waiters; the caller guards it with a lock. join
// gives a ticket, or false when limit waiters are already in line. take
// gives the slot to ticket when it is free and ticket is first in line.
// leave takes a waiter out of line (timeout, cancellation); release frees
// the slot.
#define GUEST_IMAGE_QUEUE_MAX 16
struct guest_image_queue {
    bool held;
    int count;
    unsigned long waiting[GUEST_IMAGE_QUEUE_MAX];
    unsigned long next;
};
bool guest_image_queue_join(struct guest_image_queue *queue, int limit, unsigned long *ticket);
bool guest_image_queue_take(struct guest_image_queue *queue, unsigned long ticket);
void guest_image_queue_leave(struct guest_image_queue *queue, unsigned long ticket);
void guest_image_queue_release(struct guest_image_queue *queue);

// --- termios ble: Bluetooth LE devices ---

#define GUEST_BLE_SCAN_DEFAULT 5          // termios ble scan -d, in seconds
#define GUEST_BLE_SCAN_MAX 60
#define GUEST_BLE_NAME_SCAN 4             // the scan that looks for name:TEXT, in seconds
#define GUEST_BLE_TIMEOUT_DEFAULT 10      // -T: connecting, and each discovery, read and write
#define GUEST_BLE_TIMEOUT_MAX 60
#define GUEST_BLE_NOTIFY_MAX 86400        // termios ble notify -d, in seconds
#define GUEST_BLE_COUNT_MAX 1000000       // termios ble notify --count
#define GUEST_BLE_CONNECTIONS_MAX 4       // at a time, over all commands
#define GUEST_BLE_WRITE_MAX 512           // bytes in one characteristic write
#define GUEST_BLE_DEVICES_MAX 256         // devices one scan lists
#define GUEST_BLE_SERVICES_MAX 32         // services termios ble info lists
#define GUEST_BLE_CHARACTERISTICS_MAX 32  // characteristics it lists per service
#define GUEST_BLE_ADVERTISED_MAX 16       // advertised services a scan lists per device
#define GUEST_BLE_FILTERS_MAX 8           // --service options of one scan
#define GUEST_BLE_NAME_MAX 64             // characters of a device name
#define GUEST_BLE_NAME_BYTES_MAX 248      // UTF-8 bytes of a name as advertised (the most Bluetooth carries)
#define GUEST_BLE_QUEUE_MAX 1024          // values or chunks that wait for a slow reader
#define GUEST_BLE_UART_INPUT_MAX 4096     // bytes of input that wait for the device
#define GUEST_BLE_UART_MAX 86400          // termios ble uart -d, in seconds
#define GUEST_BLE_UART_QUIET 1            // seconds without a byte that end uart after its input
// Exit statuses of termios ble beside the shared ones: Bluetooth is off,
// missing, or not allowed for Termios in the iOS settings; the device was
// not found, or it disconnected.
#define GUEST_BLE_EXIT_UNAVAILABLE 8
#define GUEST_BLE_EXIT_NOT_FOUND 9
// A UUID as termios ble takes it, in either letter case: 4 hex digits (a
// 16-bit UUID) or the 36-character form with hyphens. Writes its canonical
// bytes to out and returns their number: 2 for a UUID on the Bluetooth Base
// UUID (0000XXXX-0000-1000-8000-00805F9B34FB), else 16. 0 when text is not
// such a UUID.
size_t guest_ble_parse_uuid(const char *text, uint8_t out[16]);
// A device identifier: the 36-character form only, in either letter case,
// never shortened. False for anything else.
bool guest_ble_parse_identifier(const char *text, uint8_t out[16]);
// The canonical bytes of a UUID as CoreBluetooth gives it (CBUUID.data: 2, 4
// or 16 bytes, the most significant first): 2 bytes when it is a 16-bit UUID
// on the Bluetooth Base UUID, else 16 (a 32-bit UUID is written in full).
// Returns the number written, or 0 for another length.
size_t guest_ble_canonical_uuid(const uint8_t *bytes, size_t length, uint8_t out[16]);
// The text of canonical UUID bytes: 4 uppercase hex digits for 2 bytes, the
// uppercase 36-character form for 16; nil for another length.
NSString *guest_ble_uuid_text(const uint8_t *uuid, size_t length);
// Bytes as lowercase hex without separators.
NSString *guest_ble_hex(NSData *data);
// A name a device chose, for the terminal or JSON: line breaks, controls and
// bidirectional characters removed, spaces collapsed, at most
// GUEST_BLE_NAME_MAX characters. nil when nothing is left.
NSString *guest_ble_name(NSString *name);
// Whether advertised, a name as the device advertises it (before any
// cleaning), is exactly text: the same UTF-8 bytes, with no cleaning and no
// Unicode normalisation, for termios ble DEVICE name:TEXT. False for nil.
bool guest_ble_name_matches(NSString *advertised, const char *text);
// How termios ble names DEVICE in its permission prompt: "device TEXT" for
// an identifier, 'the device named "TEXT"' for name:TEXT, where TEXT is the
// guest's text cleaned with guest_clean_line and cut to
// GUEST_BLE_DETAIL_MAX characters.
#define GUEST_BLE_DETAIL_MAX 80
NSString *guest_ble_device_detail(const char *text, bool by_name);
// The names of the properties (CBCharacteristicProperties bits) that
// termios ble info prints, in this order: broadcast, read,
// write-without-response, write, notify, indicate, signed-write, extended.
NSArray<NSString *> *guest_ble_properties(unsigned long properties);
// data in pieces of at most maximum bytes, in order. maximum is at most
// GUEST_BLE_WRITE_MAX; 0 counts as 20, the least any connection takes.
// Empty data gives no pieces.
NSArray<NSData *> *guest_ble_split(NSData *data, NSUInteger maximum);
// One device a scan saw, as termios ble scan --json prints it: identifier,
// name (cleaned with guest_ble_name, or null), rssi in dBm (null for 127,
// which CoreBluetooth reports when it has none), services (at most
// GUEST_BLE_ADVERTISED_MAX) and connectable (1, 0, or -1 for null when the
// advertisement does not say).
NSDictionary *guest_ble_device(NSString *identifier, NSString *name, long rssi, NSArray<NSString *> *services,
        int connectable);
// termios ble scan's output for such devices, the strongest signal first,
// then by identifier: one JSON array with json, otherwise one line per
// device, "IDENTIFIER RSSI CONNECTABLE NAME SERVICES" separated by tabs,
// where RSSI is a number or "-", CONNECTABLE is connectable,
// not-connectable or "-", and SERVICES are separated by commas ("-" for no
// name or no service).
NSData *guest_ble_scan_output(NSArray<NSDictionary *> *devices, bool json);
// termios ble info's text for a device as {identifier, name, services:
// [{uuid, characteristics: [{uuid, properties}]}]}: a line "device
// IDENTIFIER NAME", then for each service "service UUID" and an indented
// "characteristic UUID PROPERTIES" line (properties separated by commas)
// for each of its characteristics.
NSData *guest_ble_info_text(NSDictionary *device);
// One JSON array and a newline, with the escapes of guest_json_line.
NSData *guest_json_array_line(NSArray *array);

// --- termios location: one position as JSON ---

// A position as Core Location reports it (CLLocation). Apple marks a value
// it has none for with a negative accuracy (or, for speed and course, a
// negative value); floor is meaningful only with has_floor.
struct guest_location_fix {
    double latitude, longitude;
    double horizontal_accuracy;      // metres; negative: no position
    double altitude, vertical_accuracy;   // metres above sea level; accuracy <= 0: no altitude
    double speed, speed_accuracy;    // metres per second
    double course, course_accuracy;  // degrees from true north
    double timestamp;                // seconds since 1970
    bool has_floor;
    long floor;
    int simulated;                   // 1 or 0, or -1 when iOS does not say
};
// The JSON object termios location prints: latitude, longitude, accuracy,
// altitude, vertical_accuracy, speed, speed_accuracy, course,
// course_accuracy and floor, each null where iOS has no value; timestamp
// (ISO 8601, UTC, milliseconds) and age (seconds before now, at least 0);
// simulated when iOS says. nil when the fix holds no position.
NSDictionary *guest_location_json(const struct guest_location_fix *fix, double now);
// termios location -T: 1 to 600 seconds.
#define GUEST_LOCATION_MAX_WAIT 600

// --- termios say -v and termios haptic -d (GuestDevice.m) ---

// The voice termios say -v WANTED names, among voices given as dictionaries
// with identifier, name and language: the one whose identifier is WANTED,
// else the first whose name is WANTED ignoring case, among those whose
// language starts with LANGUAGE (ignoring case) when LANGUAGE is not nil.
// NSNotFound when none.
NSUInteger guest_voice_index(NSArray<NSDictionary *> *voices, NSString *wanted, NSString *language);
// A whole number of milliseconds from 1 to GUEST_HAPTIC_MAX_MS; false
// otherwise.
#define GUEST_HAPTIC_MAX_MS 5000
bool guest_parse_haptic_ms(const char *text, long *ms);

// --- termios camera --list (GuestMedia.m) ---

// One camera as termios camera --list prints it: id (the device's unique
// identifier), position (back, front or unspecified, from
// AVCaptureDevicePosition), type (wide-angle, ultra-wide, telephoto, dual,
// dual-wide, triple, true-depth or lidar-depth; another device type as
// iOS names it) and name.
NSDictionary *guest_camera_entry(NSString *identifier, NSString *deviceType, long position, NSString *name);

// The photo sizes a camera's formats offer, as termios camera --list
// prints them: each size given as a two-number array (width, height) once,
// as {"width": W, "height": H}, largest area first; sizes that are not
// positive whole numbers are left out.
NSArray<NSDictionary *> *guest_camera_sizes(NSArray<NSArray<NSNumber *> *> *sizes);

// --- termios toast (GuestBanner.m) ---

#define GUEST_TOAST_MAX_CHARS 300
#define GUEST_TOAST_MAX_LINES 6
// The text a toast shows: control and bidirectional formatting characters
// removed, tabs as spaces, white space trimmed at both ends, at most
// GUEST_TOAST_MAX_LINES lines and GUEST_TOAST_MAX_CHARS characters, a cut
// marked with "…". Empty when nothing is left.
NSString *guest_toast_text(NSString *text);
// A colour as Android's Color.parseColor reads it, as termux-toast takes it:
// #RRGGBB, #AARRGGBB, or one of the names Android knows (black, darkgray,
// gray, lightgray, white, red, green, blue, yellow, cyan, magenta, aqua,
// fuchsia, darkgrey, grey, lightgrey, lime, maroon, navy, olive, purple,
// silver, teal), in any case. False for anything else.
bool guest_parse_color(const char *text, uint32_t *argb);
// The contrast ratio of two colours (0xRRGGBB; any alpha byte is ignored),
// as WCAG defines it: 1 for the same colour, 21 for black on white.
double guest_contrast_ratio(uint32_t a, uint32_t b);
#define GUEST_TOAST_MIN_CONTRAST 3.0
// The colour of a toast's text on background (0xRRGGBB, drawn opaque): the
// one asked for when it has a contrast of at least GUEST_TOAST_MIN_CONTRAST
// with the background (*ignored false), otherwise black or white, whichever
// reads better (*ignored true when one was asked for).
uint32_t guest_toast_text_color(uint32_t background, bool asked, uint32_t foreground, bool *ignored);

// --- termios sms (GuestShare.m) ---

#define GUEST_SMS_MAX_RECIPIENTS 10
#define GUEST_SMS_NUMBER_MAX 32
#define GUEST_SMS_TEXT_MAX 2000
// The recipients of termios sms -n: phone numbers separated by commas, each
// as termux-telephony-call takes one: digits with an optional leading +,
// spaces and hyphens dropped, at most GUEST_SMS_NUMBER_MAX characters without
// them; no * or # (service codes), no empty entry, at most
// GUEST_SMS_MAX_RECIPIENTS. nil with *error saying what is wrong.
NSArray<NSString *> *guest_sms_recipients(const char *text, NSString **error);
// The message text: control characters removed except newline and tab, at
// most GUEST_SMS_TEXT_MAX characters. nil with *error when it is longer or
// nothing is left.
NSString *guest_sms_text(NSString *text, NSString **error);

// --- termios contacts --all (GuestMedia.m) ---

// The list termios contacts --all prints, in the form termux-contact-list
// prints: one {"name", "number"} per contact that has a phone number (its
// first), sorted by name as the Contacts app sorts (case and diacritics
// ignored), names and numbers cleaned of control characters and cut to 200
// characters. Each input entry has name (a string) and numbers (strings).
NSArray<NSDictionary *> *guest_contact_list(NSArray<NSDictionary *> *contacts);

// --- The host fault log, for the About screen (AboutViewController.m) ---

// The last line of host-faults.log (platform/native_fault_app.c: seconds
// since 1970, a space, the fault's line), without the time, with control
// characters shown as "?" and cut to 300 characters; *date is the time, or
// nil when the line does not start with one. nil when the text holds no line.
// Only the app's own interface shows it: the line holds addresses of the
// app's code, which guest programs must not read.
NSString *guest_fault_log_last(NSData *data, NSDate **date);

#endif
