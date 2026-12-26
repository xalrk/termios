// Keep-alive policy state machine (see KeepAlivePolicy.h).

#include <math.h>
#include <stdio.h>
#include <string.h>
#include "KeepAlivePolicy.h"

#define BATTERY_HYSTERESIS 5 // percentage points
#define AUTO_MECHANISMS (KEEPALIVE_LOCATION | KEEPALIVE_AUDIO)

void keepalive_settings_default(struct keepalive_settings *settings) {
    *settings = (struct keepalive_settings) {
        .mechanisms = AUTO_MECHANISMS,
        .automatic = true,
        .always = false,
        .persist = false,
        .low_battery_percent = 20,
        .thermal_limit = KEEPALIVE_THERMAL_SERIOUS,
    };
}

void keepalive_policy_init(struct keepalive_policy *policy, const struct keepalive_settings *settings) {
    memset(policy, 0, sizeof(*policy));
    policy->settings = *settings;
}

static void update_trips(struct keepalive_policy *policy, const struct keepalive_conditions *conditions) {
    const struct keepalive_settings *settings = &policy->settings;
    bool known = conditions->battery_level >= 0;
    // UIDevice reports a float in steps of 0.01 (0.2f is 0.2000000030 as a
    // double): compare whole percentages.
    long percent = known ? lround(conditions->battery_level * 100) : -1;
    if (settings->low_battery_percent <= 0 || conditions->charging || !known) {
        policy->battery_tripped = false;
    } else if (policy->battery_tripped) {
        if (percent >= settings->low_battery_percent + BATTERY_HYSTERESIS)
            policy->battery_tripped = false;
    } else if (percent <= settings->low_battery_percent) {
        policy->battery_tripped = true;
    }

    // Released at the limit, held again only two states lower (serious
    // clears at nominal), so a phone hovering between two states does not
    // restart the mechanisms each time.
    if (settings->thermal_limit >= KEEPALIVE_THERMAL_NEVER)
        policy->thermal_tripped = false;
    else if (conditions->thermal_state >= settings->thermal_limit)
        policy->thermal_tripped = true;
    else if (conditions->thermal_state <= settings->thermal_limit - 2)
        policy->thermal_tripped = false;
}

void keepalive_policy_update(struct keepalive_policy *policy, const struct keepalive_conditions *conditions,
        struct keepalive_decision *decision) {
    update_trips(policy, conditions);
    const struct keepalive_settings *settings = &policy->settings;
    *decision = (struct keepalive_decision) {.hold = 0, .reason = KEEPALIVE_ACTIVE};
    if (conditions->disabled) {
        decision->reason = KEEPALIVE_DISABLED;
        return;
    }
    if (settings->mechanisms == 0) {
        decision->reason = KEEPALIVE_MODE_OFF;
        return;
    }
    bool busy = conditions->busy_jobs > 0;
    if (!settings->always && !busy && conditions->programs == 0) {
        decision->reason = KEEPALIVE_RELEASED;
        return;
    }
    if (policy->battery_tripped) {
        decision->reason = KEEPALIVE_LOW_BATTERY;
        return;
    }
    if (policy->thermal_tripped) {
        decision->reason = KEEPALIVE_THERMAL;
        return;
    }
    unsigned hold = settings->mechanisms;
    if (!busy || !conditions->continued_available)
        hold &= ~(unsigned) KEEPALIVE_CONTINUED;
    if (settings->automatic) {
        // Never prompts: location joins only once the user has allowed it.
        // A program that merely runs in a session is held with audio alone,
        // without the location indicator.
        if (!conditions->location_authorized || (!settings->always && !busy))
            hold &= ~(unsigned) KEEPALIVE_LOCATION;
    } else if ((hold & KEEPALIVE_LOCATION) && conditions->location_undetermined) {
        decision->ask_location = true;
    }
    decision->hold = hold;
    if (hold == 0)
        decision->reason = KEEPALIVE_UNAVAILABLE;
}

static const struct {
    const char *name;
    unsigned mechanism;
} mechanism_names[] = {
    {"location", KEEPALIVE_LOCATION},
    {"audio", KEEPALIVE_AUDIO},
    {"continued", KEEPALIVE_CONTINUED},
};
#define MECHANISM_COUNT (sizeof(mechanism_names) / sizeof(mechanism_names[0]))

bool keepalive_parse_mode(const char *text, unsigned *mechanisms, bool *automatic) {
    if (strcmp(text, "off") == 0) {
        *mechanisms = 0;
        *automatic = false;
        return true;
    }
    if (strcmp(text, "auto") == 0) {
        *mechanisms = AUTO_MECHANISMS;
        *automatic = true;
        return true;
    }
    if (strcmp(text, "both") == 0) {
        *mechanisms = KEEPALIVE_LOCATION | KEEPALIVE_AUDIO;
        *automatic = false;
        return true;
    }
    unsigned result = 0;
    bool is_automatic = false;
    const char *cursor = text;
    for (;;) {
        const char *comma = strchr(cursor, ',');
        size_t length = comma != NULL ? (size_t) (comma - cursor) : strlen(cursor);
        bool found = false;
        if (length == 4 && strncmp(cursor, "auto", 4) == 0) {
            result |= AUTO_MECHANISMS;
            is_automatic = found = true;
        }
        for (size_t i = 0; i < MECHANISM_COUNT; i++) {
            if (strlen(mechanism_names[i].name) == length && strncmp(cursor, mechanism_names[i].name, length) == 0) {
                result |= mechanism_names[i].mechanism;
                found = true;
            }
        }
        if (!found)
            return false;
        if (comma == NULL)
            break;
        cursor = comma + 1;
    }
    *mechanisms = result;
    *automatic = is_automatic;
    return true;
}

void keepalive_format_mode(unsigned mechanisms, bool automatic, char *buffer, size_t size) {
    if (size == 0)
        return;
    buffer[0] = '\0';
    if (mechanisms == 0) {
        snprintf(buffer, size, "off");
        return;
    }
    if (automatic) {
        snprintf(buffer, size, (mechanisms & KEEPALIVE_CONTINUED) ? "auto,continued" : "auto");
        return;
    }
    size_t used = 0;
    for (size_t i = 0; i < MECHANISM_COUNT; i++) {
        if (!(mechanisms & mechanism_names[i].mechanism))
            continue;
        int n = snprintf(buffer + used, size - used, "%s%s", used > 0 ? "," : "", mechanism_names[i].name);
        if (n < 0 || (size_t) n >= size - used)
            return;
        used += (size_t) n;
    }
}

const char *keepalive_reason_name(enum keepalive_reason reason) {
    switch (reason) {
        case KEEPALIVE_ACTIVE: return "active";
        case KEEPALIVE_MODE_OFF: return "mode off";
        case KEEPALIVE_RELEASED: return "off, no busy job";
        case KEEPALIVE_LOW_BATTERY: return "released: low battery";
        case KEEPALIVE_THERMAL: return "released: device too hot";
        case KEEPALIVE_UNAVAILABLE: return "no mechanism can run";
        case KEEPALIVE_DISABLED: return "disabled by the app";
    }
    return "unknown";
}

bool keepalive_parse_thermal(const char *text, int *limit) {
    if (strcmp(text, "serious") == 0)
        *limit = KEEPALIVE_THERMAL_SERIOUS;
    else if (strcmp(text, "critical") == 0)
        *limit = KEEPALIVE_THERMAL_CRITICAL;
    else if (strcmp(text, "never") == 0)
        *limit = KEEPALIVE_THERMAL_NEVER;
    else
        return false;
    return true;
}

const char *keepalive_thermal_name(int state) {
    switch (state) {
        case KEEPALIVE_THERMAL_NOMINAL: return "nominal";
        case KEEPALIVE_THERMAL_FAIR: return "fair";
        case KEEPALIVE_THERMAL_SERIOUS: return "serious";
        case KEEPALIVE_THERMAL_CRITICAL: return "critical";
        case KEEPALIVE_THERMAL_NEVER: return "never";
    }
    return "unknown";
}

// --- Background task identifiers ---

bool keepalive_identifier_permitted(const char *identifier, const char *const *permitted, size_t count) {
    size_t length = strlen(identifier);
    for (size_t i = 0; i < count; i++) {
        const char *entry = permitted[i];
        if (entry == NULL)
            continue;
        size_t entry_length = strlen(entry);
        if (entry_length >= 2 && strcmp(entry + entry_length - 2, ".*") == 0) {
            size_t prefix = entry_length - 1; // keeps the dot
            if (length > prefix && strncmp(identifier, entry, prefix) == 0)
                return true;
        } else if (strcmp(identifier, entry) == 0) {
            return true;
        }
    }
    return false;
}

bool keepalive_identifier_for(const char *bundle, const char *suffix, const char *const *permitted,
        size_t count, char *buffer, size_t size) {
    if (bundle == NULL || bundle[0] == '\0')
        return false;
    int n = snprintf(buffer, size, "%s.%s", bundle, suffix);
    if (n < 0 || (size_t) n >= size)
        return false;
    return keepalive_identifier_permitted(buffer, permitted, count);
}

const char *keepalive_identifier_with_suffix(const char *suffix, const char *const *permitted, size_t count) {
    size_t suffix_length = strlen(suffix);
    for (size_t i = 0; i < count; i++) {
        const char *entry = permitted[i];
        if (entry == NULL || strchr(entry, '*') != NULL)
            continue;
        size_t length = strlen(entry);
        if (length > suffix_length + 1 && entry[length - suffix_length - 1] == '.' &&
                strcmp(entry + length - suffix_length, suffix) == 0)
            return entry;
    }
    return NULL;
}

bool keepalive_guest_may_set_persist(bool on, bool keepalive_always) {
    return !on || keepalive_always;
}
