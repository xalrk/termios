#ifndef KEEPALIVE_POLICY_H
#define KEEPALIVE_POLICY_H

// The keep-alive policy as a pure state machine: which background mechanisms
// to hold given the user's settings and the device's condition. Plain C, so it
// is unit-tested on Linux and macOS. The coordinator (KeepAlive.m) feeds it
// conditions and starts or stops the mechanisms it returns.

#include <stdbool.h>
#include <stddef.h>

enum {
    KEEPALIVE_LOCATION = 1u << 0,  // location updates
    KEEPALIVE_AUDIO = 1u << 1,     // a mixable audio session playing silence
    KEEPALIVE_CONTINUED = 1u << 2, // BGContinuedProcessingTask (iOS 26), busy jobs only
};
#define KEEPALIVE_ALL (KEEPALIVE_LOCATION | KEEPALIVE_AUDIO | KEEPALIVE_CONTINUED)

// Thermal states, as NSProcessInfoThermalState.
enum { KEEPALIVE_THERMAL_NOMINAL, KEEPALIVE_THERMAL_FAIR, KEEPALIVE_THERMAL_SERIOUS, KEEPALIVE_THERMAL_CRITICAL };
#define KEEPALIVE_THERMAL_NEVER 4

struct keepalive_settings {
    unsigned mechanisms;      // the mode; 0 is "off"
    bool automatic;           // "auto": location only when already authorised
    bool always;              // hold even when no job is busy ("on")
    bool persist;             // restore "on" at the next launch
    int low_battery_percent;  // release at or below this level unless charging; 0 never
    int thermal_limit;        // release at or above this thermal state, until two states lower;
                              // KEEPALIVE_THERMAL_NEVER never
};

struct keepalive_conditions {
    double battery_level;     // 0 to 1, or negative when unknown
    bool charging;            // charging or full
    int thermal_state;        // KEEPALIVE_THERMAL_*
    unsigned busy_jobs;
    unsigned programs;        // sessions with a program running, while Termios is off the screen
    bool location_authorized; // when in use or always
    bool location_undetermined;
    bool continued_available; // iOS 26 or later with a permitted identifier
    bool disabled;            // native code (safe mode) forbids every mechanism
};

enum keepalive_reason {
    KEEPALIVE_ACTIVE,         // the decision holds at least one mechanism
    KEEPALIVE_MODE_OFF,       // the mode selects no mechanism
    KEEPALIVE_RELEASED,       // keep-alive is off, no job is busy and no program runs
    KEEPALIVE_LOW_BATTERY,
    KEEPALIVE_THERMAL,
    KEEPALIVE_UNAVAILABLE,    // the mode's mechanisms cannot run now (auto without permission and no audio)
    KEEPALIVE_DISABLED,       // turned off by native code, such as safe mode
};

struct keepalive_decision {
    unsigned hold;            // mechanisms to hold now
    enum keepalive_reason reason;
    bool ask_location;        // location was chosen explicitly and permission is undetermined
};

struct keepalive_policy {
    struct keepalive_settings settings;
    bool battery_tripped;     // released for low battery; cleared by charging or 5 points more
    bool thermal_tripped;
};

void keepalive_settings_default(struct keepalive_settings *settings);
void keepalive_policy_init(struct keepalive_policy *policy, const struct keepalive_settings *settings);
// Updates the trip state from the conditions and decides what to hold.
void keepalive_policy_update(struct keepalive_policy *policy, const struct keepalive_conditions *conditions,
        struct keepalive_decision *decision);

// Parses "off", "auto" (audio, and location once permitted), "location",
// "audio", "continued", "both" (location and audio) or a comma-separated list
// of these names, such as "auto,continued". Returns false for anything else.
bool keepalive_parse_mode(const char *text, unsigned *mechanisms, bool *automatic);
// Formats the mode in the form keepalive_parse_mode accepts.
void keepalive_format_mode(unsigned mechanisms, bool automatic, char *buffer, size_t size);
const char *keepalive_reason_name(enum keepalive_reason reason);
// Parses "serious", "critical" or "never".
bool keepalive_parse_thermal(const char *text, int *limit);
const char *keepalive_thermal_name(int state);

// Whether a guest command may set "persist" to on: keep-alive would then come
// back at every later launch, so only when the keepalive permission is at
// "always" (keepalive_always), set by the owner, and never on a grant that
// lasts only while Termios is in the foreground. Turning it off is always
// allowed.
bool keepalive_guest_may_set_persist(bool on, bool keepalive_always);

// --- Background task identifiers ---

// True when identifier is listed in permitted, either exactly or through an
// entry ending in ".*" whose prefix (with the dot) begins the identifier and
// is followed by at least one character.
bool keepalive_identifier_permitted(const char *identifier, const char *const *permitted, size_t count);
// Builds "BUNDLE.SUFFIX" into buffer and returns true when the result is
// permitted. The system requires continued-processing identifiers to begin
// with the running bundle identifier, which an installer may have rewritten.
bool keepalive_identifier_for(const char *bundle, const char *suffix, const char *const *permitted,
        size_t count, char *buffer, size_t size);
// Finds the first permitted entry with no wildcard that ends in ".SUFFIX"
// (for example ".refresh"), for task types registered by exact name.
const char *keepalive_identifier_with_suffix(const char *suffix, const char *const *permitted, size_t count);

#endif
