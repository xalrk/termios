// Unit tests for app/KeepAlivePolicy.c; tests/background/run.sh builds and runs them.

#include <stdio.h>
#include <string.h>
#include "KeepAlivePolicy.h"

static int failures;

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition); \
        failures++; \
    } \
} while (0)

static struct keepalive_conditions normal(void) {
    return (struct keepalive_conditions) {
        .battery_level = 0.8,
        .charging = false,
        .thermal_state = KEEPALIVE_THERMAL_NOMINAL,
        .busy_jobs = 0,
        .location_authorized = true,
        .location_undetermined = false,
        .continued_available = true,
    };
}

static struct keepalive_policy policy_with(const char *mode, bool always) {
    struct keepalive_settings settings;
    keepalive_settings_default(&settings);
    CHECK(keepalive_parse_mode(mode, &settings.mechanisms, &settings.automatic));
    settings.always = always;
    struct keepalive_policy policy;
    keepalive_policy_init(&policy, &settings);
    return policy;
}

static void test_defaults(void) {
    struct keepalive_settings settings;
    keepalive_settings_default(&settings);
    CHECK(settings.automatic);
    // Continued processing (a system progress view) is opt-in.
    CHECK(settings.mechanisms == (KEEPALIVE_LOCATION | KEEPALIVE_AUDIO));
    CHECK(!settings.always);
    CHECK(!settings.persist);
    CHECK(settings.low_battery_percent == 20);
    CHECK(settings.thermal_limit == KEEPALIVE_THERMAL_SERIOUS);
}

static void test_off_and_released(void) {
    struct keepalive_decision decision;
    struct keepalive_conditions conditions = normal();

    struct keepalive_policy policy = policy_with("off", true);
    conditions.busy_jobs = 3;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == 0);
    CHECK(decision.reason == KEEPALIVE_MODE_OFF);

    // "off" with a mode: held only while a job is busy.
    policy = policy_with("audio", false);
    conditions.busy_jobs = 0;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == 0);
    CHECK(decision.reason == KEEPALIVE_RELEASED);
    conditions.busy_jobs = 1;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == KEEPALIVE_AUDIO);
    CHECK(decision.reason == KEEPALIVE_ACTIVE);
}

// A program running in a session holds the app like a busy job, with audio
// alone in auto, and never past the battery and thermal limits.
static void test_programs(void) {
    struct keepalive_decision decision;
    struct keepalive_conditions conditions = normal();
    struct keepalive_policy policy = policy_with("auto", false);
    conditions.programs = 1;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == KEEPALIVE_AUDIO);
    CHECK(decision.reason == KEEPALIVE_ACTIVE);
    conditions.busy_jobs = 1;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == (KEEPALIVE_LOCATION | KEEPALIVE_AUDIO));
    conditions.busy_jobs = 0;
    conditions.battery_level = 0.2;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == 0 && decision.reason == KEEPALIVE_LOW_BATTERY);
    conditions.battery_level = 0.8;
    conditions.disabled = true;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == 0 && decision.reason == KEEPALIVE_DISABLED);
    conditions.disabled = false;
    conditions.programs = 0;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == 0 && decision.reason == KEEPALIVE_RELEASED);
    policy = policy_with("off", false);
    conditions.programs = 2;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == 0 && decision.reason == KEEPALIVE_MODE_OFF);
}

static void test_auto(void) {
    struct keepalive_decision decision;
    struct keepalive_conditions conditions = normal();
    struct keepalive_policy policy = policy_with("auto", true);

    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == (KEEPALIVE_LOCATION | KEEPALIVE_AUDIO));
    CHECK(!decision.ask_location);

    // Never asks for location in auto; audio alone holds.
    conditions.location_authorized = false;
    conditions.location_undetermined = true;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == KEEPALIVE_AUDIO);
    CHECK(!decision.ask_location);

    // auto alone never starts continued processing.
    conditions.busy_jobs = 1;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == KEEPALIVE_AUDIO);
    // auto,continued adds it for busy jobs when available.
    policy = policy_with("auto,continued", true);
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == (KEEPALIVE_AUDIO | KEEPALIVE_CONTINUED));
    conditions.continued_available = false;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == KEEPALIVE_AUDIO);
}

static void test_explicit_location(void) {
    struct keepalive_decision decision;
    struct keepalive_conditions conditions = normal();
    struct keepalive_policy policy = policy_with("location", true);
    conditions.location_authorized = false;
    conditions.location_undetermined = true;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == KEEPALIVE_LOCATION);
    CHECK(decision.ask_location);

    // Denied: still held, so status shows the mechanism and why it is not running.
    conditions.location_undetermined = false;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == KEEPALIVE_LOCATION);
    CHECK(!decision.ask_location);
}

static void test_continued_only(void) {
    struct keepalive_decision decision;
    struct keepalive_conditions conditions = normal();
    struct keepalive_policy policy = policy_with("continued", true);
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == 0);
    CHECK(decision.reason == KEEPALIVE_UNAVAILABLE);
    conditions.busy_jobs = 2;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == KEEPALIVE_CONTINUED);
}

static void test_battery(void) {
    struct keepalive_decision decision;
    struct keepalive_conditions conditions = normal();
    struct keepalive_policy policy = policy_with("both", true);

    conditions.battery_level = 0.21;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == (KEEPALIVE_LOCATION | KEEPALIVE_AUDIO));
    conditions.battery_level = 0.20;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == 0);
    CHECK(decision.reason == KEEPALIVE_LOW_BATTERY);
    // Hysteresis: 22 percent is not enough to resume.
    conditions.battery_level = 0.22;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.reason == KEEPALIVE_LOW_BATTERY);
    conditions.battery_level = 0.25;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.reason == KEEPALIVE_ACTIVE);
    // Charging never trips, and clears a trip.
    conditions.battery_level = 0.05;
    conditions.charging = true;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.reason == KEEPALIVE_ACTIVE);
    conditions.charging = false;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.reason == KEEPALIVE_LOW_BATTERY);
    conditions.charging = true;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.reason == KEEPALIVE_ACTIVE);
    // Unknown level never trips.
    conditions.charging = false;
    conditions.battery_level = -1;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.reason == KEEPALIVE_ACTIVE);
    // A floor of 0 turns the check off.
    policy.settings.low_battery_percent = 0;
    conditions.battery_level = 0.01;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.reason == KEEPALIVE_ACTIVE);
}

static void test_thermal(void) {
    struct keepalive_decision decision;
    struct keepalive_conditions conditions = normal();
    struct keepalive_policy policy = policy_with("audio", true);
    conditions.thermal_state = KEEPALIVE_THERMAL_FAIR;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.reason == KEEPALIVE_ACTIVE);
    conditions.thermal_state = KEEPALIVE_THERMAL_SERIOUS;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.reason == KEEPALIVE_THERMAL);
    CHECK(decision.hold == 0);
    // Hysteresis: fair is not cool enough to hold again; nominal is.
    conditions.thermal_state = KEEPALIVE_THERMAL_FAIR;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.reason == KEEPALIVE_THERMAL);
    conditions.thermal_state = KEEPALIVE_THERMAL_NOMINAL;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.reason == KEEPALIVE_ACTIVE);
    conditions.thermal_state = KEEPALIVE_THERMAL_FAIR;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.reason == KEEPALIVE_ACTIVE);

    int limit = 0;
    CHECK(keepalive_parse_thermal("critical", &limit) && limit == KEEPALIVE_THERMAL_CRITICAL);
    policy.settings.thermal_limit = limit;
    conditions.thermal_state = KEEPALIVE_THERMAL_SERIOUS;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.reason == KEEPALIVE_ACTIVE);
    CHECK(keepalive_parse_thermal("never", &limit) && limit == KEEPALIVE_THERMAL_NEVER);
    policy.settings.thermal_limit = limit;
    conditions.thermal_state = KEEPALIVE_THERMAL_CRITICAL;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.reason == KEEPALIVE_ACTIVE);
    CHECK(!keepalive_parse_thermal("warm", &limit));
    CHECK(strcmp(keepalive_thermal_name(KEEPALIVE_THERMAL_SERIOUS), "serious") == 0);
}

// set persist on from the guest needs keepalive at always: a session
// grant must not make keep-alive come back at every launch.
static void test_guest_persist(void) {
    CHECK(keepalive_guest_may_set_persist(true, true));
    CHECK(!keepalive_guest_may_set_persist(true, false));
    CHECK(keepalive_guest_may_set_persist(false, false));
    CHECK(keepalive_guest_may_set_persist(false, true));
}

static void test_disabled(void) {
    struct keepalive_decision decision;
    struct keepalive_conditions conditions = normal();
    struct keepalive_policy policy = policy_with("auto", true);
    conditions.busy_jobs = 2;
    conditions.disabled = true;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == 0);
    CHECK(decision.reason == KEEPALIVE_DISABLED);
    CHECK(!decision.ask_location);
    // Disabled wins over the battery and the explicit location prompt.
    policy = policy_with("location", true);
    conditions.battery_level = 0.05;
    conditions.location_authorized = false;
    conditions.location_undetermined = true;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.reason == KEEPALIVE_DISABLED);
    CHECK(!decision.ask_location);
    conditions.disabled = false;
    conditions.battery_level = 0.8;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.hold == KEEPALIVE_LOCATION);
    CHECK(strcmp(keepalive_reason_name(KEEPALIVE_DISABLED), "disabled by the app") == 0);
}

// UIDevice.batteryLevel is a float: 0.2f must count as 20 percent.
static void test_battery_float(void) {
    struct keepalive_decision decision;
    struct keepalive_conditions conditions = normal();
    struct keepalive_policy policy = policy_with("audio", true);
    conditions.battery_level = (double) 0.21f;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.reason == KEEPALIVE_ACTIVE);
    conditions.battery_level = (double) 0.2f;
    CHECK(conditions.battery_level > 0.2); // the trap
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.reason == KEEPALIVE_LOW_BATTERY);
    conditions.battery_level = (double) 0.24f;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.reason == KEEPALIVE_LOW_BATTERY);
    conditions.battery_level = (double) 0.25f;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.reason == KEEPALIVE_ACTIVE);
}

static void test_battery_before_thermal(void) {
    struct keepalive_decision decision;
    struct keepalive_conditions conditions = normal();
    struct keepalive_policy policy = policy_with("audio", true);
    conditions.battery_level = 0.1;
    conditions.thermal_state = KEEPALIVE_THERMAL_CRITICAL;
    keepalive_policy_update(&policy, &conditions, &decision);
    CHECK(decision.reason == KEEPALIVE_LOW_BATTERY);
    CHECK(policy.thermal_tripped);
}

static void test_mode_text(void) {
    unsigned mechanisms = 99;
    bool automatic = true;
    char text[64];
    CHECK(keepalive_parse_mode("location,audio", &mechanisms, &automatic));
    CHECK(mechanisms == (KEEPALIVE_LOCATION | KEEPALIVE_AUDIO) && !automatic);
    keepalive_format_mode(mechanisms, automatic, text, sizeof(text));
    CHECK(strcmp(text, "location,audio") == 0);
    CHECK(keepalive_parse_mode("audio,continued", &mechanisms, &automatic));
    keepalive_format_mode(mechanisms, automatic, text, sizeof(text));
    CHECK(strcmp(text, "audio,continued") == 0);
    CHECK(keepalive_parse_mode("auto", &mechanisms, &automatic) && automatic &&
            mechanisms == (KEEPALIVE_LOCATION | KEEPALIVE_AUDIO));
    keepalive_format_mode(mechanisms, automatic, text, sizeof(text));
    CHECK(strcmp(text, "auto") == 0);
    CHECK(keepalive_parse_mode("auto,continued", &mechanisms, &automatic) && automatic &&
            mechanisms == KEEPALIVE_ALL);
    keepalive_format_mode(mechanisms, automatic, text, sizeof(text));
    CHECK(strcmp(text, "auto,continued") == 0);
    CHECK(keepalive_parse_mode("off", &mechanisms, &automatic) && mechanisms == 0);
    keepalive_format_mode(mechanisms, automatic, text, sizeof(text));
    CHECK(strcmp(text, "off") == 0);
    CHECK(!keepalive_parse_mode("", &mechanisms, &automatic));
    CHECK(!keepalive_parse_mode("gps", &mechanisms, &automatic));
    CHECK(!keepalive_parse_mode("audio,", &mechanisms, &automatic));
    CHECK(!keepalive_parse_mode("audiox", &mechanisms, &automatic));
    CHECK(!keepalive_parse_mode("loc", &mechanisms, &automatic));
    keepalive_format_mode(KEEPALIVE_ALL, false, text, 6);
    CHECK(strlen(text) < 6);
    CHECK(strcmp(keepalive_reason_name(KEEPALIVE_LOW_BATTERY), "released: low battery") == 0);
}

static void test_identifiers(void) {
    const char *permitted[] = {
        "io.github.xalrk.termios.refresh",
        "io.github.xalrk.termios.processing",
        "io.github.xalrk.termios.continued.*",
        "*",
        NULL,
    };
    size_t count = sizeof(permitted) / sizeof(permitted[0]);
    char id[128];
    CHECK(keepalive_identifier_for("io.github.xalrk.termios", "continued.job-1", permitted, count, id, sizeof(id)));
    CHECK(strcmp(id, "io.github.xalrk.termios.continued.job-1") == 0);
    // An installer appended a team suffix: no longer permitted.
    CHECK(!keepalive_identifier_for("io.github.xalrk.termios.ABCDE12345", "continued.job-1", permitted, count, id,
            sizeof(id)));
    // The wildcard needs at least one character after the dot.
    CHECK(!keepalive_identifier_permitted("io.github.xalrk.termios.continued.", permitted, count));
    CHECK(!keepalive_identifier_permitted("io.github.xalrk.termios.continued", permitted, count));
    CHECK(keepalive_identifier_permitted("io.github.xalrk.termios.refresh", permitted, count));
    CHECK(!keepalive_identifier_permitted("io.github.xalrk.termios.refresh2", permitted, count));
    // A bare "*" is not a ".*" suffix entry and matches only itself.
    CHECK(!keepalive_identifier_permitted("anything", permitted, count));
    CHECK(!keepalive_identifier_for("", "continued.x", permitted, count, id, sizeof(id)));
    CHECK(!keepalive_identifier_for("io.github.xalrk.termios", "continued.x", permitted, count, id, 10));

    const char *renamed[] = {"io.github.xalrk.termios.*"};
    CHECK(keepalive_identifier_for("io.github.xalrk.termios.ABCDE12345", "continued.job", renamed, 1, id, sizeof(id)));

    CHECK(strcmp(keepalive_identifier_with_suffix("refresh", permitted, count), "io.github.xalrk.termios.refresh") == 0);
    CHECK(strcmp(keepalive_identifier_with_suffix("processing", permitted, count),
            "io.github.xalrk.termios.processing") == 0);
    CHECK(keepalive_identifier_with_suffix("continued", permitted, count) == NULL);
    const char *bare[] = {"refresh"};
    CHECK(keepalive_identifier_with_suffix("refresh", bare, 1) == NULL);
}

int main(void) {
    test_defaults();
    test_off_and_released();
    test_auto();
    test_programs();
    test_explicit_location();
    test_continued_only();
    test_battery();
    test_thermal();
    test_battery_before_thermal();
    test_battery_float();
    test_disabled();
    test_mode_text();
    test_identifiers();
    test_guest_persist();
    if (failures != 0) {
        fprintf(stderr, "keep-alive policy: %d failures\n", failures);
        return 1;
    }
    printf("keep-alive policy: all tests passed\n");
    return 0;
}
