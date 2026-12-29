// Tests the guest policy decision core (app/GuestPolicyCore.c): the
// capability table, decisions, session grants, rate limits, URL
// canonicalisation and display escaping. Builds with any C11 compiler.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "app/GuestPolicyCore.h"

static unsigned checks;
#define CHECK(condition) do { checks++; if (!(condition)) { \
    fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition); exit(1); } } while (0)

static struct guest_policy policy;
static struct guest_session session;

static struct guest_decision decide(enum guest_capability capability, const char *key, double now) {
    return guest_policy_decide(&policy, &session, capability, key, now);
}

static void expect(enum guest_capability capability, const char *key, double now,
        enum guest_verdict verdict, enum guest_reason reason) {
    struct guest_decision decision = decide(capability, key, now);
    if (decision.verdict != verdict || decision.reason != reason) {
        fprintf(stderr, "%s %s at %.1f: got verdict %d reason %s, want %d %s\n",
                guest_capability_get(capability)->id, key, now, decision.verdict,
                guest_reason_text(decision.reason), verdict, guest_reason_text(reason));
        exit(1);
    }
    checks++;
}

static void reset(void) {
    guest_policy_defaults(&policy);
    guest_session_reset(&session);
}

static void test_table(void) {
    static const struct { const char *id, *group; enum guest_level level; } defaults[] = {
        {"info", "info", GUEST_LEVEL_ALWAYS}, {"haptic", "haptic", GUEST_LEVEL_ALWAYS},
        {"say", "say", GUEST_LEVEL_ALWAYS}, {"notify", "notify", GUEST_LEVEL_ALWAYS},
        {"dialog", "dialog", GUEST_LEVEL_ALWAYS}, {"share", "share", GUEST_LEVEL_ALWAYS},
        {"open-in", "open-in", GUEST_LEVEL_ALWAYS}, {"open.web", "open", GUEST_LEVEL_SESSION},
        {"open.scheme", "open", GUEST_LEVEL_OFF}, {"shortcut", "shortcut", GUEST_LEVEL_ASK},
        {"clipboard.read", "clipboard", GUEST_LEVEL_SESSION}, {"clipboard.write", "clipboard", GUEST_LEVEL_ALWAYS},
        {"location", "location", GUEST_LEVEL_OFF}, {"keepalive", "keepalive", GUEST_LEVEL_SESSION},
        {"preview.local", "preview", GUEST_LEVEL_ALWAYS}, {"preview.remote", "preview", GUEST_LEVEL_SESSION},
        {"install.link", "install-ipa", GUEST_LEVEL_ASK}, {"automation", "automation", GUEST_LEVEL_OFF},
        {"auth", "auth", GUEST_LEVEL_ASK}, {"secret", "secret", GUEST_LEVEL_ASK},
        {"photos", "pick", GUEST_LEVEL_ALWAYS}, {"camera", "camera", GUEST_LEVEL_ALWAYS},
        {"contacts", "contacts", GUEST_LEVEL_ALWAYS}, {"speech", "listen", GUEST_LEVEL_ASK},
        {"record", "record", GUEST_LEVEL_ASK}, {"download", "download", GUEST_LEVEL_SESSION},
        {"vision", "vision", GUEST_LEVEL_ALWAYS}, {"torch", "torch", GUEST_LEVEL_ALWAYS},
        {"brightness", "brightness", GUEST_LEVEL_ALWAYS}, {"audio", "audio", GUEST_LEVEL_ALWAYS},
        {"sensor", "sensor", GUEST_LEVEL_SESSION}, {"network", "network", GUEST_LEVEL_ALWAYS},
        {"files.pick", "files", GUEST_LEVEL_ALWAYS}, {"files.mount", "files", GUEST_LEVEL_ALWAYS},
        {"files.export", "export", GUEST_LEVEL_ALWAYS}, {"quicklook", "quicklook", GUEST_LEVEL_ALWAYS},
        {"busy", "busy", GUEST_LEVEL_ALWAYS}, {"notify.ask", "notify", GUEST_LEVEL_ALWAYS},
        {"web.local", "web", GUEST_LEVEL_ALWAYS}, {"web.remote", "web", GUEST_LEVEL_SESSION},
        {"serve", "serve", GUEST_LEVEL_ALWAYS}, {"shortcuts.run", "shortcuts.run", GUEST_LEVEL_OFF},
        {"shortcuts.locked", "shortcuts.locked", GUEST_LEVEL_OFF},
        {"shortcuts.jobs", "shortcuts.jobs", GUEST_LEVEL_OFF},
        {"net.device-services", "net.device-services", GUEST_LEVEL_OFF},
        {"net.listen", "net.listen", GUEST_LEVEL_OFF},
        {"ssh.sign", "ssh", GUEST_LEVEL_OFF}, {"ssh.key", "ssh", GUEST_LEVEL_OFF},
        {"jit", "jit", GUEST_LEVEL_OFF}, {"midi", "midi", GUEST_LEVEL_ASK},
        {"web.persistent", "web", GUEST_LEVEL_OFF}, {"bluetooth", "bluetooth", GUEST_LEVEL_OFF},
        {"camera.capture", "camera", GUEST_LEVEL_OFF}, {"contacts.list", "contacts", GUEST_LEVEL_OFF},
        {"admin", "sudo", GUEST_LEVEL_ASK},
    };
    CHECK(sizeof(defaults) / sizeof(defaults[0]) == GUEST_CAP_COUNT);
    // Root is never given without the owner: no "always", and every prompt
    // needs authentication.
    {
        struct guest_policy admin;
        guest_policy_defaults(&admin);
        CHECK(!guest_policy_set_level(&admin, GUEST_CAP_ADMIN, GUEST_LEVEL_ALWAYS));
        CHECK(guest_policy_set_level(&admin, GUEST_CAP_ADMIN, GUEST_LEVEL_OFF));
        CHECK(!guest_policy_set_level(&admin, GUEST_CAP_ADMIN, GUEST_LEVEL_SESSION));
        CHECK(guest_capability_get(GUEST_CAP_ADMIN)->auth_every_use);
    }
    reset();
    for (int i = 0; i < GUEST_CAP_COUNT; i++) {
        const struct guest_capability_info *info = guest_capability_get(i);
        CHECK(guest_capability_from_id(info->id) == i);
        CHECK(strcmp(info->id, defaults[i].id) == 0 && strcmp(info->group, defaults[i].group) == 0);
        CHECK(info->default_level == defaults[i].level);
        CHECK(policy.levels[i] == defaults[i].level);
        CHECK(info->levels & GUEST_LEVEL_BIT(info->default_level));
        CHECK((info->key_kind != GUEST_KEY_NONE) == (guest_policy_list_index(i) >= 0));
        CHECK((info->key_levels != 0) == (info->key_kind != GUEST_KEY_NONE));
        CHECK(info->safe_mode == (i == GUEST_CAP_INFO || i == GUEST_CAP_HAPTIC));
    }
    CHECK(guest_capability_from_id("nope") == -1 && guest_capability_from_id(NULL) == -1);
    for (int i = 0; i < GUEST_LEVEL_COUNT; i++)
        CHECK(guest_level_from_id(guest_level_id(i)) == i);
    // Levels the table does not offer cannot be set.
    CHECK(!guest_policy_set_level(&policy, GUEST_CAP_INSTALL, GUEST_LEVEL_ALWAYS));
    CHECK(!guest_policy_set_level(&policy, GUEST_CAP_OPEN_SCHEME, GUEST_LEVEL_ALWAYS));
    CHECK(!guest_policy_set_level(&policy, GUEST_CAP_SHORTCUT, GUEST_LEVEL_ALWAYS));
    CHECK(!guest_policy_set_level(&policy, GUEST_CAP_AUTOMATION, GUEST_LEVEL_ALWAYS));
    CHECK(!guest_policy_set_level(&policy, GUEST_CAP_OPEN_WEB, GUEST_LEVEL_ALWAYS));
    CHECK(!guest_policy_set_level(&policy, GUEST_CAP_INFO, GUEST_LEVEL_ASK));
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_CLIPBOARD_READ, GUEST_LEVEL_ALWAYS));
    CHECK(!guest_policy_set_entry(&policy, GUEST_CAP_INFO, "x", GUEST_LEVEL_ALWAYS));
    CHECK(!guest_policy_set_entry(&policy, GUEST_CAP_OPEN_WEB, "example.com", GUEST_LEVEL_SESSION));
    CHECK(!guest_policy_set_entry(&policy, GUEST_CAP_INSTALL, "x", GUEST_LEVEL_ASK));

    // Coarse levels: the most restrictive part that is not off.
    reset();
    CHECK(guest_policy_group_level(&policy, "open") == GUEST_LEVEL_SESSION);
    CHECK(guest_policy_group_level(&policy, "clipboard") == GUEST_LEVEL_SESSION);
    CHECK(guest_policy_group_level(&policy, "preview") == GUEST_LEVEL_SESSION);
    CHECK(guest_policy_group_level(&policy, "location") == GUEST_LEVEL_OFF);
    CHECK(guest_policy_group_level(&policy, "info") == GUEST_LEVEL_ALWAYS);
    CHECK(guest_policy_group_level(&policy, "nope") == -1);
    CHECK(guest_policy_effective_level(&policy, GUEST_CAP_OPEN_SCHEME) == GUEST_LEVEL_OFF);
    CHECK(guest_policy_set_entry(&policy, GUEST_CAP_OPEN_SCHEME, "mailto", GUEST_LEVEL_ASK));
    CHECK(guest_policy_effective_level(&policy, GUEST_CAP_OPEN_SCHEME) == GUEST_LEVEL_ASK);
    CHECK(guest_policy_group_level(&policy, "open") == GUEST_LEVEL_ASK);
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_OPEN_WEB, GUEST_LEVEL_OFF));
    CHECK(guest_policy_group_level(&policy, "open") == GUEST_LEVEL_ASK);
    CHECK(guest_policy_set_entry(&policy, GUEST_CAP_OPEN_SCHEME, "mailto", GUEST_LEVEL_OFF));
    CHECK(guest_policy_group_level(&policy, "open") == GUEST_LEVEL_OFF);
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_PREVIEW_REMOTE, GUEST_LEVEL_OFF));
    CHECK(guest_policy_group_level(&policy, "preview") == GUEST_LEVEL_ALWAYS);
    policy.safe_mode = true;
    CHECK(guest_policy_group_level(&policy, "preview") == GUEST_LEVEL_OFF);
    CHECK(guest_policy_group_level(&policy, "haptic") == GUEST_LEVEL_ALWAYS);
}

static void test_defaults(void) {
    reset();
    expect(GUEST_CAP_INFO, "", 0, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
    expect(GUEST_CAP_SHARE, "", 0, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
    expect(GUEST_CAP_CLIPBOARD_WRITE, "", 0, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
    expect(GUEST_CAP_PREVIEW_LOOPBACK, "", 0, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
    expect(GUEST_CAP_LOCATION, "", 0, GUEST_VERDICT_DENY, GUEST_REASON_OFF);
    expect(GUEST_CAP_AUTOMATION, "", 0, GUEST_VERDICT_DENY, GUEST_REASON_OFF);
    // Shortcuts actions that run commands: off until turned on, never a
    // prompt, and off again in safe mode.
    expect(GUEST_CAP_SHORTCUTS_RUN, "", 0, GUEST_VERDICT_DENY, GUEST_REASON_OFF);
    CHECK(!guest_policy_set_level(&policy, GUEST_CAP_SHORTCUTS_RUN, GUEST_LEVEL_ASK));
    CHECK(!guest_policy_set_level(&policy, GUEST_CAP_SHORTCUTS_RUN, GUEST_LEVEL_SESSION));
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_SHORTCUTS_RUN, GUEST_LEVEL_ALWAYS));
    expect(GUEST_CAP_SHORTCUTS_RUN, "", 0, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
    policy.safe_mode = true;
    CHECK(decide(GUEST_CAP_SHORTCUTS_RUN, "", 0).verdict == GUEST_VERDICT_DENY);
    reset();
    // Runs while the phone is locked: a second switch, off by default, never
    // a prompt, off in safe mode.
    expect(GUEST_CAP_SHORTCUTS_LOCKED, "", 0, GUEST_VERDICT_DENY, GUEST_REASON_OFF);
    CHECK(!guest_policy_set_level(&policy, GUEST_CAP_SHORTCUTS_LOCKED, GUEST_LEVEL_ASK));
    CHECK(!guest_policy_set_level(&policy, GUEST_CAP_SHORTCUTS_LOCKED, GUEST_LEVEL_SESSION));
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_SHORTCUTS_LOCKED, GUEST_LEVEL_ALWAYS));
    expect(GUEST_CAP_SHORTCUTS_LOCKED, "", 0, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
    policy.safe_mode = true;
    CHECK(decide(GUEST_CAP_SHORTCUTS_LOCKED, "", 0).verdict == GUEST_VERDICT_DENY);
    reset();
    // Queue Job: off by default, off or always only, never a prompt, refused
    // in safe mode.
    expect(GUEST_CAP_SHORTCUTS_JOBS, "", 0, GUEST_VERDICT_DENY, GUEST_REASON_OFF);
    CHECK(!guest_policy_set_level(&policy, GUEST_CAP_SHORTCUTS_JOBS, GUEST_LEVEL_ASK));
    CHECK(!guest_policy_set_level(&policy, GUEST_CAP_SHORTCUTS_JOBS, GUEST_LEVEL_SESSION));
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_SHORTCUTS_JOBS, GUEST_LEVEL_ALWAYS));
    expect(GUEST_CAP_SHORTCUTS_JOBS, "", 0, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
    policy.safe_mode = true;
    CHECK(decide(GUEST_CAP_SHORTCUTS_JOBS, "", 0).verdict == GUEST_VERDICT_DENY);
    reset();
    // The switches: the phone's device services and servers on the network
    // (the kernel's), and web pages with saved sign-ins: off by default, off
    // or always only, raising one needs authentication, and safe mode turns
    // it off.
    static const enum guest_capability switches[] = {GUEST_CAP_DEVICE_SERVICES, GUEST_CAP_NET_LISTEN,
            GUEST_CAP_WEB_PERSISTENT};
    for (size_t i = 0; i < sizeof(switches) / sizeof(switches[0]); i++) {
        enum guest_capability cap = switches[i];
        const struct guest_capability_info *info = guest_capability_get(cap);
        CHECK(info->auth_always && !info->safe_mode && !info->offer_session);
        expect(cap, "", 0, GUEST_VERDICT_DENY, GUEST_REASON_OFF);
        CHECK(guest_policy_effective_level(&policy, cap) == GUEST_LEVEL_OFF);
        CHECK(!guest_policy_set_level(&policy, cap, GUEST_LEVEL_ASK));
        CHECK(!guest_policy_set_level(&policy, cap, GUEST_LEVEL_SESSION));
        {
            struct guest_policy before = policy;
            CHECK(guest_policy_set_level(&policy, cap, GUEST_LEVEL_ALWAYS));
            CHECK(guest_policy_change_needs_auth(&before, &policy));
            CHECK(!guest_policy_change_needs_auth(&policy, &before));
        }
        expect(cap, "", 0, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
        CHECK(guest_policy_effective_level(&policy, cap) == GUEST_LEVEL_ALWAYS);
        policy.safe_mode = true;
        CHECK(decide(cap, "", 0).verdict == GUEST_VERDICT_DENY);
        CHECK(guest_policy_effective_level(&policy, cap) == GUEST_LEVEL_OFF);
        reset();
    }
    // The JIT lane: off by default and in safe mode; every level can be set,
    // raising it needs authentication, and a session grant is offered.
    {
        const struct guest_capability_info *info = guest_capability_get(GUEST_CAP_JIT);
        CHECK(info->default_level == GUEST_LEVEL_OFF && !info->safe_mode && info->offer_session);
        expect(GUEST_CAP_JIT, "", 0, GUEST_VERDICT_DENY, GUEST_REASON_OFF);
        CHECK(guest_policy_effective_level(&policy, GUEST_CAP_JIT) == GUEST_LEVEL_OFF);
        struct guest_policy before = policy;
        CHECK(guest_policy_set_level(&policy, GUEST_CAP_JIT, GUEST_LEVEL_ASK));
        CHECK(guest_policy_change_needs_auth(&before, &policy));
        CHECK(!guest_policy_change_needs_auth(&policy, &before));
        struct guest_decision asked = decide(GUEST_CAP_JIT, "", 0);
        CHECK(asked.verdict == GUEST_VERDICT_PROMPT && asked.reason == GUEST_REASON_ASK && !asked.needs_auth);
        CHECK(guest_policy_set_level(&policy, GUEST_CAP_JIT, GUEST_LEVEL_SESSION));
        CHECK(decide(GUEST_CAP_JIT, "", 0).offer_session);
        before = policy;
        CHECK(guest_policy_set_level(&policy, GUEST_CAP_JIT, GUEST_LEVEL_ALWAYS));
        CHECK(guest_policy_change_needs_auth(&before, &policy));
        expect(GUEST_CAP_JIT, "", 0, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
        policy.safe_mode = true;
        expect(GUEST_CAP_JIT, "", 0, GUEST_VERDICT_DENY, GUEST_REASON_SAFE_MODE);
        CHECK(guest_policy_effective_level(&policy, GUEST_CAP_JIT) == GUEST_LEVEL_OFF);
        reset();
    }
    // Bluetooth: off by default, as location is, with the same levels:
    // never "ask every time"; the session level asks once and offers the
    // session; always needs authentication; safe mode turns it off.
    {
        const struct guest_capability_info *info = guest_capability_get(GUEST_CAP_BLUETOOTH);
        const struct guest_capability_info *location = guest_capability_get(GUEST_CAP_LOCATION);
        CHECK(info->default_level == GUEST_LEVEL_OFF && info->levels == location->levels && !info->safe_mode &&
                info->offer_session && info->key_kind == GUEST_KEY_NONE &&
                guest_policy_list_index(GUEST_CAP_BLUETOOTH) < 0);
        CHECK(guest_capability_from_id("bluetooth") == GUEST_CAP_BLUETOOTH);
        CHECK(guest_policy_group_level(&policy, "bluetooth") == GUEST_LEVEL_OFF);
        expect(GUEST_CAP_BLUETOOTH, "", 0, GUEST_VERDICT_DENY, GUEST_REASON_OFF);
        // A lasting self-test grant does not open what is off.
        guest_session_add_grant(&session, GUEST_CAP_BLUETOOTH, "", 0, true);
        expect(GUEST_CAP_BLUETOOTH, "", 1, GUEST_VERDICT_DENY, GUEST_REASON_OFF);
        guest_session_reset(&session);
        CHECK(!guest_policy_set_level(&policy, GUEST_CAP_BLUETOOTH, GUEST_LEVEL_ASK));
        CHECK(decide(GUEST_CAP_BLUETOOTH, "x", 0).reason == GUEST_REASON_INVALID);
        struct guest_policy before = policy;
        CHECK(guest_policy_set_level(&policy, GUEST_CAP_BLUETOOTH, GUEST_LEVEL_SESSION));
        CHECK(guest_policy_change_needs_auth(&before, &policy));
        struct guest_decision asked = decide(GUEST_CAP_BLUETOOTH, "", 0);
        CHECK(asked.verdict == GUEST_VERDICT_PROMPT && asked.reason == GUEST_REASON_ASK_SESSION && asked.offer_session);
        guest_session_record(&session, GUEST_CAP_BLUETOOTH, "", true, true, GUEST_ANSWER_SESSION, 0);
        expect(GUEST_CAP_BLUETOOTH, "", 1, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
        guest_session_end_grants(&session);
        CHECK(decide(GUEST_CAP_BLUETOOTH, "", 2).verdict == GUEST_VERDICT_PROMPT);
        before = policy;
        CHECK(guest_policy_set_level(&policy, GUEST_CAP_BLUETOOTH, GUEST_LEVEL_ALWAYS));
        CHECK(guest_policy_change_needs_auth(&before, &policy));
        expect(GUEST_CAP_BLUETOOTH, "", 3, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
        policy.safe_mode = true;
        expect(GUEST_CAP_BLUETOOTH, "", 3, GUEST_VERDICT_DENY, GUEST_REASON_SAFE_MODE);
        CHECK(guest_policy_effective_level(&policy, GUEST_CAP_BLUETOOTH) == GUEST_LEVEL_OFF);
        reset();
    }
    // camera.capture and contacts.list: off by default with the levels of
    // location, so a picture without the shutter or the whole address book
    // is never one tap on a prompt away until the user, authenticated, turns
    // the permission on; safe mode turns them off. The coarse groups keep
    // the level of the picker and shutter permissions they sit beside.
    {
        const enum guest_capability caps[] = {GUEST_CAP_CAMERA_CAPTURE, GUEST_CAP_CONTACTS_LIST};
        const char *const groups[] = {"camera", "contacts"};
        const struct guest_capability_info *location = guest_capability_get(GUEST_CAP_LOCATION);
        for (unsigned i = 0; i < 2; i++) {
            enum guest_capability cap = caps[i];
            const struct guest_capability_info *info = guest_capability_get(cap);
            CHECK(info->default_level == GUEST_LEVEL_OFF && info->levels == location->levels && !info->safe_mode &&
                    info->offer_session && info->auth_always && !info->auth_every_use &&
                    info->key_kind == GUEST_KEY_NONE && guest_policy_list_index(cap) < 0 && info->rate > 0);
            CHECK(guest_capability_from_id(info->id) == (int) cap);
            CHECK(guest_policy_group_level(&policy, groups[i]) == GUEST_LEVEL_ALWAYS);
            expect(cap, "", 0, GUEST_VERDICT_DENY, GUEST_REASON_OFF);
            guest_session_add_grant(&session, cap, "", 0, true);
            expect(cap, "", 1, GUEST_VERDICT_DENY, GUEST_REASON_OFF);
            guest_session_reset(&session);
            CHECK(!guest_policy_set_level(&policy, cap, GUEST_LEVEL_ASK));
            CHECK(decide(cap, "x", 0).reason == GUEST_REASON_INVALID);
            struct guest_policy before = policy;
            CHECK(guest_policy_set_level(&policy, cap, GUEST_LEVEL_SESSION));
            CHECK(guest_policy_change_needs_auth(&before, &policy));
            CHECK(!guest_policy_change_needs_auth(&policy, &before));
            struct guest_decision asked = decide(cap, "", 0);
            CHECK(asked.verdict == GUEST_VERDICT_PROMPT && asked.reason == GUEST_REASON_ASK_SESSION &&
                    asked.offer_session && asked.offer_hold && !asked.needs_auth);
            guest_session_record(&session, cap, "", true, true, GUEST_ANSWER_SESSION, 0);
            expect(cap, "", 1, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
            guest_session_end_grants(&session);
            CHECK(decide(cap, "", 2).verdict == GUEST_VERDICT_PROMPT);
            before = policy;
            CHECK(guest_policy_set_level(&policy, cap, GUEST_LEVEL_ALWAYS));
            CHECK(guest_policy_change_needs_auth(&before, &policy));
            expect(cap, "", 3, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
            policy.safe_mode = true;
            expect(cap, "", 3, GUEST_VERDICT_DENY, GUEST_REASON_SAFE_MODE);
            CHECK(guest_policy_effective_level(&policy, cap) == GUEST_LEVEL_OFF);
            reset();
        }
        // The pickers and the shutter keep their own levels: camera and
        // contacts are unaffected by the new permissions, and the reverse.
        CHECK(guest_policy_set_level(&policy, GUEST_CAP_CAMERA_CAPTURE, GUEST_LEVEL_ALWAYS));
        expect(GUEST_CAP_CAMERA, "", 0, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
        CHECK(guest_policy_set_level(&policy, GUEST_CAP_CONTACTS, GUEST_LEVEL_OFF));
        expect(GUEST_CAP_CONTACTS_LIST, "", 0, GUEST_VERDICT_DENY, GUEST_REASON_OFF);
        CHECK(guest_policy_group_level(&policy, "contacts") == GUEST_LEVEL_OFF);
        reset();
    }
    // MIDI: asks every time by default, without a session grant until the
    // user chooses the session level; always needs authentication; safe
    // mode turns it off.
    {
        const struct guest_capability_info *info = guest_capability_get(GUEST_CAP_MIDI);
        CHECK(info->default_level == GUEST_LEVEL_ASK && !info->safe_mode && info->key_kind == GUEST_KEY_NONE);
        struct guest_decision asked = decide(GUEST_CAP_MIDI, "", 0);
        CHECK(asked.verdict == GUEST_VERDICT_PROMPT && asked.reason == GUEST_REASON_ASK && !asked.offer_session);
        guest_session_add_grant(&session, GUEST_CAP_MIDI, "", 0, true);
        CHECK(decide(GUEST_CAP_MIDI, "", 1).verdict == GUEST_VERDICT_PROMPT);
        struct guest_policy before = policy;
        CHECK(guest_policy_set_level(&policy, GUEST_CAP_MIDI, GUEST_LEVEL_ALWAYS));
        CHECK(guest_policy_change_needs_auth(&before, &policy));
        expect(GUEST_CAP_MIDI, "", 1, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
        policy.safe_mode = true;
        expect(GUEST_CAP_MIDI, "", 1, GUEST_VERDICT_DENY, GUEST_REASON_SAFE_MODE);
        reset();
    }
    // Requests made for one program (the host bus) cool down and rate-limit
    // per program: one program's denials and prompts never hold back
    // another's, and the commands' own bucket is untouched; a shared backstop
    // still bounds all of them together.
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_SSH_SIGN, GUEST_LEVEL_ASK));
    CHECK(guest_policy_decide_for(&policy, &session, GUEST_CAP_SSH_SIGN, "", "bus:1", 0).verdict ==
            GUEST_VERDICT_PROMPT);
    guest_session_record_for(&session, GUEST_CAP_SSH_SIGN, "", "bus:1", false, true, GUEST_ANSWER_DENY, 0);
    CHECK(guest_policy_decide_for(&policy, &session, GUEST_CAP_SSH_SIGN, "", "bus:1", 1).reason ==
            GUEST_REASON_COOLDOWN);
    CHECK(guest_policy_decide_for(&policy, &session, GUEST_CAP_SSH_SIGN, "", "bus:2", 1).verdict ==
            GUEST_VERDICT_PROMPT);
    CHECK(decide(GUEST_CAP_SSH_SIGN, "", 1).verdict == GUEST_VERDICT_PROMPT);
    guest_session_record_for(&session, GUEST_CAP_SSH_SIGN, "", "bus:3", false, true, GUEST_ANSWER_TIMEOUT, 1);
    CHECK(guest_policy_decide_for(&policy, &session, GUEST_CAP_SSH_SIGN, "", "bus:3", 2).reason ==
            GUEST_REASON_COOLDOWN);
    CHECK(guest_policy_decide_for(&policy, &session, GUEST_CAP_SSH_SIGN, "", "bus:3",
            2 + GUEST_PROMPT_COOLDOWN_SECONDS).verdict == GUEST_VERDICT_PROMPT);
    // Three prompts use up bus:1's own bucket.
    for (int i = 0; i < 3; i++)
        guest_session_record_for(&session, GUEST_CAP_SSH_SIGN, "", "bus:1", true, true, GUEST_ANSWER_ONCE, 40);
    struct guest_decision limited = guest_policy_decide_for(&policy, &session, GUEST_CAP_SSH_SIGN, "", "bus:1", 40);
    CHECK(limited.reason == GUEST_REASON_PROMPT_LIMIT && limited.retry_after > 0);
    CHECK(guest_policy_decide_for(&policy, &session, GUEST_CAP_SSH_SIGN, "", "bus:2", 40).verdict ==
            GUEST_VERDICT_PROMPT);
    CHECK(decide(GUEST_CAP_SSH_SIGN, "", 40).verdict == GUEST_VERDICT_PROMPT);
    // The backstop: many programs at once still stop at its burst.
    for (int i = 0; i < 20; i++) {
        char id[32];
        snprintf(id, sizeof(id), "bus:%d", 100 + i);
        guest_session_record_for(&session, GUEST_CAP_SSH_SIGN, "", id, true, true, GUEST_ANSWER_ONCE, 50);
    }
    CHECK(guest_policy_decide_for(&policy, &session, GUEST_CAP_SSH_SIGN, "", "bus:999", 50).reason ==
            GUEST_REASON_PROMPT_LIMIT);
    CHECK(decide(GUEST_CAP_SSH_SIGN, "", 50).verdict == GUEST_VERDICT_PROMPT);
    // The backstop's last token is kept for a program that has not prompted
    // recently: many programs that just prompted stop one short of it.
    reset();
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_SSH_SIGN, GUEST_LEVEL_ASK));
    for (int i = 0; i < 9; i++) {
        char id[32];
        snprintf(id, sizeof(id), "exe:/tmp/flood%d", i);
        guest_session_record_for(&session, GUEST_CAP_SSH_SIGN, "", id, true, true, GUEST_ANSWER_ONCE, 100);
    }
    // One token left: refused to a program that prompted in the last minute,
    CHECK(guest_policy_decide_for(&policy, &session, GUEST_CAP_SSH_SIGN, "", "exe:/tmp/flood0", 100).reason ==
            GUEST_REASON_PROMPT_LIMIT);
    // given to one that has not.
    CHECK(guest_policy_decide_for(&policy, &session, GUEST_CAP_SSH_SIGN, "", "exe:/usr/bin/ssh", 100).verdict ==
            GUEST_VERDICT_PROMPT);
    // The flood case: one program's many connections share its id, so after
    // its own three prompts it waits, and another program still prompts.
    reset();
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_SSH_SIGN, GUEST_LEVEL_ASK));
    for (int i = 0; i < 30; i++) {
        struct guest_decision d = guest_policy_decide_for(&policy, &session, GUEST_CAP_SSH_SIGN, "",
                "exe:/tmp/flood", 200);
        if (d.verdict == GUEST_VERDICT_PROMPT)
            guest_session_record_for(&session, GUEST_CAP_SSH_SIGN, "", "exe:/tmp/flood", true, true,
                    GUEST_ANSWER_ONCE, 200);
    }
    CHECK(guest_policy_decide_for(&policy, &session, GUEST_CAP_SSH_SIGN, "", "exe:/tmp/flood", 200).reason ==
            GUEST_REASON_PROMPT_LIMIT);
    CHECK(guest_policy_decide_for(&policy, &session, GUEST_CAP_SSH_SIGN, "",
            "exe:/usr/local/libexec/termios-bus/termios-ssh-agent", 200).verdict == GUEST_VERDICT_PROMPT);
    // An id too long for the table is refused, not truncated into another's.
    char long_id[GUEST_REQUESTER_MAX + 1];
    memset(long_id, 'x', GUEST_REQUESTER_MAX);
    long_id[GUEST_REQUESTER_MAX] = 0;
    CHECK(guest_policy_decide_for(&policy, &session, GUEST_CAP_SSH_SIGN, "", long_id, 60).reason ==
            GUEST_REASON_INVALID);
    reset();
    // The SSH agent: signing and key changes are off by default, can only be
    // raised to ask (never session or always), raising them needs
    // authentication, key changes need it at every use, and safe mode turns
    // both off again.
    for (int i = 0; i < 2; i++) {
        enum guest_capability cap = i == 0 ? GUEST_CAP_SSH_SIGN : GUEST_CAP_SSH_KEY;
        const struct guest_capability_info *info = guest_capability_get(cap);
        CHECK(info->default_level == GUEST_LEVEL_OFF && !info->safe_mode && !info->offer_session);
        expect(cap, "", 0, GUEST_VERDICT_DENY, GUEST_REASON_OFF);
        CHECK(guest_policy_effective_level(&policy, cap) == GUEST_LEVEL_OFF);
        CHECK(!guest_policy_set_level(&policy, cap, GUEST_LEVEL_SESSION));
        CHECK(!guest_policy_set_level(&policy, cap, GUEST_LEVEL_ALWAYS));
        struct guest_policy before = policy;
        CHECK(guest_policy_set_level(&policy, cap, GUEST_LEVEL_ASK));
        CHECK(guest_policy_change_needs_auth(&before, &policy));
        CHECK(!guest_policy_change_needs_auth(&policy, &before));
        struct guest_decision asked = decide(cap, "", 0);
        CHECK(asked.verdict == GUEST_VERDICT_PROMPT && asked.reason == GUEST_REASON_ASK && !asked.offer_session);
        CHECK(asked.needs_auth == (cap == GUEST_CAP_SSH_KEY));
        policy.safe_mode = true;
        expect(cap, "", 0, GUEST_VERDICT_DENY, GUEST_REASON_SAFE_MODE);
        CHECK(guest_policy_effective_level(&policy, cap) == GUEST_LEVEL_OFF);
        reset();
    }
    expect(GUEST_CAP_OPEN_SCHEME, "mailto", 0, GUEST_VERDICT_DENY, GUEST_REASON_NOT_LISTED);
    expect(GUEST_CAP_SHORTCUT, "Backup", 0, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK);
    CHECK(!decide(GUEST_CAP_SHORTCUT, "Backup", 0).offer_session);
    expect(GUEST_CAP_OPEN_WEB, "example.com", 0, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
    CHECK(decide(GUEST_CAP_OPEN_WEB, "example.com", 0).offer_session);
    expect(GUEST_CAP_CLIPBOARD_READ, "", 0, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
    expect(GUEST_CAP_KEEPALIVE, "", 0, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
    expect(GUEST_CAP_PREVIEW_REMOTE, "example.com", 0, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
    struct guest_decision install = decide(GUEST_CAP_INSTALL, "", 0);
    CHECK(install.verdict == GUEST_VERDICT_PROMPT && install.needs_auth && !install.offer_session);
    // Targets must match the capability's key kind.
    expect(GUEST_CAP_OPEN_WEB, "", 0, GUEST_VERDICT_DENY, GUEST_REASON_INVALID);
    expect(GUEST_CAP_INFO, "x", 0, GUEST_VERDICT_DENY, GUEST_REASON_INVALID);
    expect(GUEST_CAP_COUNT, "", 0, GUEST_VERDICT_DENY, GUEST_REASON_INVALID);
}

static void test_session_grants(void) {
    reset();
    expect(GUEST_CAP_OPEN_WEB, "example.com", 0, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
    guest_session_record(&session, GUEST_CAP_OPEN_WEB, "example.com", true, true, GUEST_ANSWER_SESSION, 0);
    // One open every 3 seconds, even with a grant.
    expect(GUEST_CAP_OPEN_WEB, "example.com", 1, GUEST_VERDICT_DENY, GUEST_REASON_RATE_LIMITED);
    expect(GUEST_CAP_OPEN_WEB, "example.com", 3.1, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
    expect(GUEST_CAP_OPEN_WEB, "other.example", 3.1, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
    // "Allow once" leaves no grant.
    guest_session_record(&session, GUEST_CAP_OPEN_WEB, "other.example", true, true, GUEST_ANSWER_ONCE, 3.1);
    expect(GUEST_CAP_OPEN_WEB, "other.example", 6.5, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
    // Every time: a session grant does not apply.
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_OPEN_WEB, GUEST_LEVEL_ASK));
    expect(GUEST_CAP_OPEN_WEB, "example.com", 10, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK);
    // Remembered and blocked hosts; Off overrides the list.
    CHECK(guest_policy_set_entry(&policy, GUEST_CAP_OPEN_WEB, "GitHub.com", GUEST_LEVEL_ALWAYS));
    CHECK(guest_policy_set_entry(&policy, GUEST_CAP_OPEN_WEB, "bad.example", GUEST_LEVEL_OFF));
    expect(GUEST_CAP_OPEN_WEB, "github.com", 20, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
    expect(GUEST_CAP_OPEN_WEB, "bad.example", 20, GUEST_VERDICT_DENY, GUEST_REASON_OFF);
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_OPEN_WEB, GUEST_LEVEL_OFF));
    expect(GUEST_CAP_OPEN_WEB, "github.com", 30, GUEST_VERDICT_DENY, GUEST_REASON_OFF);
    CHECK(guest_policy_remove_entry(&policy, GUEST_CAP_OPEN_WEB, "github.com"));
    CHECK(guest_policy_entry_level(&policy, GUEST_CAP_OPEN_WEB, "github.com") == -1);

    // Prompt answers other than "for this session" never add a grant.
    reset();
    guest_session_record(&session, GUEST_CAP_SHORTCUT, "Backup", true, true, GUEST_ANSWER_SESSION, 0);
    CHECK(!guest_session_has_grant(&session, GUEST_CAP_SHORTCUT, "Backup", 0));
    guest_session_record(&session, GUEST_CAP_CLIPBOARD_READ, "", true, true, GUEST_ANSWER_SESSION, 0);
    expect(GUEST_CAP_CLIPBOARD_READ, "", 1, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
    // The grant table replaces its oldest entries when full.
    for (int i = 0; i < GUEST_SESSION_GRANTS + 10; i++) {
        char host[32];
        snprintf(host, sizeof(host), "h%d.example", i);
        guest_session_add_grant(&session, GUEST_CAP_OPEN_WEB, host, 2, false);
    }
    CHECK(session.grant_count == GUEST_SESSION_GRANTS);
    CHECK(guest_session_has_grant(&session, GUEST_CAP_OPEN_WEB, "h265.example", 2));
}

// "Allow for this session" ends when the app goes to the background, or when
// the grant has not been used for GUEST_SESSION_IDLE_SECONDS. Self-test
// grants (lasting) stay.
static void test_session_grant_end(void) {
    const double idle = GUEST_SESSION_IDLE_SECONDS;
    reset();
    guest_session_record(&session, GUEST_CAP_CLIPBOARD_READ, "", true, true, GUEST_ANSWER_SESSION, 100);
    expect(GUEST_CAP_CLIPBOARD_READ, "", 101, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
    // Unused for the idle period: asked again.
    expect(GUEST_CAP_CLIPBOARD_READ, "", 100 + idle - 1, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
    expect(GUEST_CAP_CLIPBOARD_READ, "", 100 + idle, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
    CHECK(!guest_session_has_grant(&session, GUEST_CAP_CLIPBOARD_READ, "", 100 + idle));
    // Each use without a prompt moves the end.
    reset();
    guest_session_record(&session, GUEST_CAP_CLIPBOARD_READ, "", true, true, GUEST_ANSWER_SESSION, 0);
    for (int i = 1; i <= 4; i++) {
        double t = i * (idle - 10);
        expect(GUEST_CAP_CLIPBOARD_READ, "", t, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
        guest_session_record(&session, GUEST_CAP_CLIPBOARD_READ, "", true, false, GUEST_ANSWER_ONCE, t);
    }
    expect(GUEST_CAP_CLIPBOARD_READ, "", 4 * (idle - 10) + idle - 1, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
    // A standing check (decide only, as the host bus clipboard notices do)
    // is no use: the subscription ends with the grant.
    double last = 4 * (idle - 10);
    for (double t = last + 60; t < last + idle; t += 60)
        expect(GUEST_CAP_CLIPBOARD_READ, "", t, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
    expect(GUEST_CAP_CLIPBOARD_READ, "", last + idle + 1, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
    // A program that reads on without a new request: each delivery is a use.
    reset();
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_LOCATION, GUEST_LEVEL_SESSION));
    guest_session_record(&session, GUEST_CAP_LOCATION, "", true, true, GUEST_ANSWER_SESSION, 0);
    for (int t = 1; t <= 3600; t++) {
        expect(GUEST_CAP_LOCATION, "", t, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
        guest_session_grant_used(&session, GUEST_CAP_LOCATION, "", t);
    }
    // Checks alone keep nothing; a delivery that comes too late brings
    // nothing back.
    for (double t = 3620; t < 3600 + idle; t += 20)
        expect(GUEST_CAP_LOCATION, "", t, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
    guest_session_grant_used(&session, GUEST_CAP_LOCATION, "", 3600 + idle);
    expect(GUEST_CAP_LOCATION, "", 3600 + idle, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
    // The background ends it at once, whatever is delivered after.
    guest_session_record(&session, GUEST_CAP_LOCATION, "", true, true, GUEST_ANSWER_SESSION, 5000);
    guest_session_end_grants(&session);
    guest_session_grant_used(&session, GUEST_CAP_LOCATION, "", 5001);
    expect(GUEST_CAP_LOCATION, "", 5001, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
    CHECK(session.grant_count == 0);
    // A hold is no grant.
    guest_session_record(&session, GUEST_CAP_LOCATION, "", false, true, GUEST_ANSWER_HOLD, 5002);
    guest_session_grant_used(&session, GUEST_CAP_LOCATION, "", 5003 + idle / 2);
    CHECK(!guest_session_has_hold(&session, GUEST_CAP_LOCATION, "", 5002 + idle));
    // A use without a grant (Always) refreshes nothing and adds nothing.
    reset();
    guest_session_record(&session, GUEST_CAP_SAY, "", true, false, GUEST_ANSWER_ONCE, 0);
    CHECK(session.grant_count == 0);

    // Going to the background ends every grant, keyed or not, at once;
    // lasting grants stay.
    reset();
    guest_session_record(&session, GUEST_CAP_CLIPBOARD_READ, "", true, true, GUEST_ANSWER_SESSION, 0);
    guest_session_record(&session, GUEST_CAP_OPEN_WEB, "example.com", true, true, GUEST_ANSWER_SESSION, 0);
    guest_session_record(&session, GUEST_CAP_KEEPALIVE, "", true, true, GUEST_ANSWER_SESSION, 0);
    guest_session_add_grant(&session, GUEST_CAP_SENSOR, "", 0, true);
    CHECK(session.grant_count == 4);
    guest_session_end_grants(&session);
    CHECK(session.grant_count == 1);
    CHECK(!guest_session_has_grant(&session, GUEST_CAP_CLIPBOARD_READ, "", 1));
    CHECK(!guest_session_has_grant(&session, GUEST_CAP_OPEN_WEB, "example.com", 1));
    CHECK(!guest_session_has_grant(&session, GUEST_CAP_KEEPALIVE, "", 1));
    expect(GUEST_CAP_CLIPBOARD_READ, "", 100, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
    expect(GUEST_CAP_SENSOR, "", 2 * idle, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
    // A new answer grants again, and a lasting grant stays lasting.
    guest_session_record(&session, GUEST_CAP_CLIPBOARD_READ, "", true, true, GUEST_ANSWER_SESSION, 5);
    expect(GUEST_CAP_CLIPBOARD_READ, "", 6, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
    guest_session_add_grant(&session, GUEST_CAP_SENSOR, "", 7, false);
    guest_session_end_grants(&session);
    expect(GUEST_CAP_SENSOR, "", 8, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
    CHECK(!guest_session_has_grant(&session, GUEST_CAP_CLIPBOARD_READ, "", 9));
}

// "Deny for now" (a hold): every program is refused without a prompt until
// the app goes to the background or GUEST_SESSION_IDLE_SECONDS pass without a
// request for it. It never changes the stored level and never applies at
// ALWAYS.
static void test_deny_hold(void) {
    const double idle = GUEST_SESSION_IDLE_SECONDS;
    reset();
    // Start: the prompt offers it below ALWAYS; the answer refuses at once and
    // for every requester, guest commands and host-bus programs alike.
    struct guest_decision first = decide(GUEST_CAP_CLIPBOARD_READ, "", 0);
    CHECK(first.verdict == GUEST_VERDICT_PROMPT && first.offer_hold);
    guest_session_record(&session, GUEST_CAP_CLIPBOARD_READ, "", false, true, GUEST_ANSWER_HOLD, 0);
    CHECK(guest_session_has_hold(&session, GUEST_CAP_CLIPBOARD_READ, "", 1));
    CHECK(!guest_session_has_grant(&session, GUEST_CAP_CLIPBOARD_READ, "", 1));
    expect(GUEST_CAP_CLIPBOARD_READ, "", 1, GUEST_VERDICT_DENY, GUEST_REASON_HELD);
    CHECK(guest_policy_decide_for(&policy, &session, GUEST_CAP_CLIPBOARD_READ, "", "exe:/usr/bin/other", 1)
            .reason == GUEST_REASON_HELD);
    CHECK(policy.levels[GUEST_CAP_CLIPBOARD_READ] == GUEST_LEVEL_SESSION);
    // Other capabilities and targets are untouched.
    expect(GUEST_CAP_OPEN_WEB, "example.com", 1, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
    // Logged once per hold; each refused request moves the end.
    CHECK(guest_session_hold_refused(&session, GUEST_CAP_CLIPBOARD_READ, "", 2));
    CHECK(!guest_session_hold_refused(&session, GUEST_CAP_CLIPBOARD_READ, "", 3));
    for (int i = 1; i <= 4; i++) {
        double t = 3 + i * (idle - 10);
        expect(GUEST_CAP_CLIPBOARD_READ, "", t, GUEST_VERDICT_DENY, GUEST_REASON_HELD);
        CHECK(!guest_session_hold_refused(&session, GUEST_CAP_CLIPBOARD_READ, "", t));
    }
    // End by time: no request for the idle period, and it asks again.
    double last = 3 + 4 * (idle - 10);
    expect(GUEST_CAP_CLIPBOARD_READ, "", last + idle - 1, GUEST_VERDICT_DENY, GUEST_REASON_HELD);
    expect(GUEST_CAP_CLIPBOARD_READ, "", last + idle, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
    CHECK(!guest_session_hold_refused(&session, GUEST_CAP_CLIPBOARD_READ, "", last + idle));
    // A new hold is logged again.
    guest_session_record(&session, GUEST_CAP_CLIPBOARD_READ, "", false, true, GUEST_ANSWER_HOLD, last + idle);
    CHECK(guest_session_hold_refused(&session, GUEST_CAP_CLIPBOARD_READ, "", last + idle + 1));

    // End by background, with session grants; lasting grants stay.
    reset();
    guest_session_record(&session, GUEST_CAP_CLIPBOARD_READ, "", false, true, GUEST_ANSWER_HOLD, 0);
    guest_session_record_for(&session, GUEST_CAP_SSH_SIGN, "", "exe:/usr/bin/ssh", false, true,
            GUEST_ANSWER_HOLD, 0);
    guest_session_add_grant(&session, GUEST_CAP_SENSOR, "", 0, true);
    CHECK(guest_session_has_hold(&session, GUEST_CAP_SSH_SIGN, "", 1));
    guest_session_end_grants(&session);
    CHECK(session.grant_count == 1);
    CHECK(!guest_session_has_hold(&session, GUEST_CAP_CLIPBOARD_READ, "", 1));
    CHECK(!guest_session_has_hold(&session, GUEST_CAP_SSH_SIGN, "", 1));
    expect(GUEST_CAP_CLIPBOARD_READ, "", 1, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);

    // A stored level of ALWAYS wins over a hold, is never offered one, and an
    // allowed use ends the hold, so it cannot outlive the change.
    reset();
    guest_session_record(&session, GUEST_CAP_CLIPBOARD_READ, "", false, true, GUEST_ANSWER_HOLD, 0);
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_CLIPBOARD_READ, GUEST_LEVEL_ALWAYS));
    expect(GUEST_CAP_CLIPBOARD_READ, "", 1, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
    guest_session_record(&session, GUEST_CAP_CLIPBOARD_READ, "", true, false, GUEST_ANSWER_ONCE, 1);
    CHECK(!guest_session_has_hold(&session, GUEST_CAP_CLIPBOARD_READ, "", 2));
    CHECK(session.grant_count == 0);
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_CLIPBOARD_READ, GUEST_LEVEL_SESSION));
    expect(GUEST_CAP_CLIPBOARD_READ, "", 2, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
    // An ALWAYS that still authenticates every use prompts, without the offer.
    reset();
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_SENSOR, GUEST_LEVEL_ASK));
    CHECK(decide(GUEST_CAP_SENSOR, "", 0).offer_hold);
    for (int c = 0; c < GUEST_CAP_COUNT; c++) {
        const struct guest_capability_info *info = guest_capability_get((enum guest_capability) c);
        if (!info->auth_every_use || info->list_only || info->key_kind != GUEST_KEY_NONE ||
                !guest_policy_set_level(&policy, (enum guest_capability) c, GUEST_LEVEL_ALWAYS))
            continue;
        struct guest_decision always = decide((enum guest_capability) c, "", 0);
        CHECK(always.verdict != GUEST_VERDICT_PROMPT || !always.offer_hold);
    }
    // A plain Deny keeps the short cooldown and no hold.
    reset();
    guest_session_record(&session, GUEST_CAP_CLIPBOARD_READ, "", false, true, GUEST_ANSWER_DENY, 0);
    expect(GUEST_CAP_CLIPBOARD_READ, "", 1, GUEST_VERDICT_DENY, GUEST_REASON_COOLDOWN);
    expect(GUEST_CAP_CLIPBOARD_READ, "", GUEST_PROMPT_COOLDOWN_SECONDS + 1, GUEST_VERDICT_PROMPT,
            GUEST_REASON_ASK_SESSION);
    CHECK(session.grant_count == 0);
    // "Allow all programs for now" after a hold ended replaces it.
    reset();
    guest_session_record(&session, GUEST_CAP_CLIPBOARD_READ, "", false, true, GUEST_ANSWER_HOLD, 0);
    guest_session_record(&session, GUEST_CAP_CLIPBOARD_READ, "", true, true, GUEST_ANSWER_SESSION, idle + 1);
    expect(GUEST_CAP_CLIPBOARD_READ, "", idle + 2, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
    CHECK(!guest_session_has_hold(&session, GUEST_CAP_CLIPBOARD_READ, "", idle + 2));
    CHECK(strcmp(guest_answer_text(GUEST_ANSWER_HOLD), "denied for now by the user") == 0);
}

static void test_lists(void) {
    reset();
    CHECK(!guest_policy_set_entry(&policy, GUEST_CAP_OPEN_SCHEME, "shortcuts", GUEST_LEVEL_ALWAYS));
    CHECK(!guest_policy_set_entry(&policy, GUEST_CAP_OPEN_SCHEME, "LiveContainer", GUEST_LEVEL_ASK));
    CHECK(!guest_policy_set_entry(&policy, GUEST_CAP_OPEN_SCHEME, "https", GUEST_LEVEL_ALWAYS));
    CHECK(!guest_policy_set_entry(&policy, GUEST_CAP_OPEN_SCHEME, "1abc", GUEST_LEVEL_ALWAYS));
    CHECK(guest_policy_set_entry(&policy, GUEST_CAP_OPEN_SCHEME, "MailTo", GUEST_LEVEL_ASK));
    CHECK(guest_policy_set_entry(&policy, GUEST_CAP_OPEN_SCHEME, "sms", GUEST_LEVEL_ALWAYS));
    expect(GUEST_CAP_OPEN_SCHEME, "mailto", 0, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK);
    CHECK(!decide(GUEST_CAP_OPEN_SCHEME, "mailto", 0).offer_session);
    expect(GUEST_CAP_OPEN_SCHEME, "sms", 0, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
    expect(GUEST_CAP_OPEN_SCHEME, "shortcuts", 0, GUEST_VERDICT_DENY, GUEST_REASON_HARD_DENIED);
    expect(GUEST_CAP_OPEN_SCHEME, "javascript", 0, GUEST_VERDICT_DENY, GUEST_REASON_HARD_DENIED);
    expect(GUEST_CAP_OPEN_SCHEME, "https", 0, GUEST_VERDICT_DENY, GUEST_REASON_HARD_DENIED);
    // A hard-denied entry smuggled into the policy is still refused.
    struct guest_policy_list *schemes = &policy.lists[guest_policy_list_index(GUEST_CAP_OPEN_SCHEME)];
    strcpy(schemes->entries[schemes->count].key, "itms-services");
    schemes->entries[schemes->count++].level = GUEST_LEVEL_ALWAYS;
    expect(GUEST_CAP_OPEN_SCHEME, "itms-services", 0, GUEST_VERDICT_DENY, GUEST_REASON_HARD_DENIED);

    CHECK(guest_policy_set_entry(&policy, GUEST_CAP_SHORTCUT, "Backup Notes", GUEST_LEVEL_ALWAYS));
    CHECK(guest_policy_set_entry(&policy, GUEST_CAP_SHORTCUT, "Send Message", GUEST_LEVEL_OFF));
    CHECK(!guest_policy_set_entry(&policy, GUEST_CAP_SHORTCUT, "Back\xe2\x80\xaeup", GUEST_LEVEL_ALWAYS));
    CHECK(!guest_policy_set_entry(&policy, GUEST_CAP_SHORTCUT, "", GUEST_LEVEL_ALWAYS));
    CHECK(!guest_policy_set_entry(&policy, GUEST_CAP_SHORTCUT, "bad\xff", GUEST_LEVEL_ALWAYS));
    expect(GUEST_CAP_SHORTCUT, "Backup Notes", 0, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
    expect(GUEST_CAP_SHORTCUT, "backup notes", 0, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK);
    expect(GUEST_CAP_SHORTCUT, "Send Message", 0, GUEST_VERDICT_DENY, GUEST_REASON_OFF);

    char key[GUEST_POLICY_KEY_MAX];
    CHECK(guest_policy_canonical_key(GUEST_CAP_OPEN_WEB, "Example.COM.", key, sizeof(key)) &&
            strcmp(key, "example.com") == 0);
    CHECK(guest_policy_canonical_key(GUEST_CAP_OPEN_WEB, "::1", key, sizeof(key)) && strcmp(key, "[::1]") == 0);
    CHECK(guest_policy_canonical_key(GUEST_CAP_PREVIEW_REMOTE, "b\xc3\xbc" "cher.de", key, sizeof(key)) &&
            strcmp(key, "xn--bcher-kva.de") == 0);
    CHECK(!guest_policy_canonical_key(GUEST_CAP_OPEN_WEB, "exa mple.com", key, sizeof(key)));
    CHECK(!guest_policy_canonical_key(GUEST_CAP_OPEN_WEB, "user@example.com", key, sizeof(key)));
    CHECK(!guest_policy_canonical_key(GUEST_CAP_OPEN_WEB, "", key, sizeof(key)));
    CHECK(guest_policy_canonical_key(GUEST_CAP_INFO, "", key, sizeof(key)) && key[0] == '\0');

    for (int i = 0; i < GUEST_POLICY_LIST_MAX; i++) {
        char host[32];
        snprintf(host, sizeof(host), "h%d.example", i);
        CHECK(guest_policy_set_entry(&policy, GUEST_CAP_PREVIEW_REMOTE, host, GUEST_LEVEL_ALWAYS));
    }
    CHECK(!guest_policy_set_entry(&policy, GUEST_CAP_PREVIEW_REMOTE, "full.example", GUEST_LEVEL_ALWAYS));
    CHECK(guest_policy_set_entry(&policy, GUEST_CAP_PREVIEW_REMOTE, "h3.example", GUEST_LEVEL_OFF));
}

static void test_safe_mode(void) {
    reset();
    policy.safe_mode = true;
    CHECK(guest_policy_set_entry(&policy, GUEST_CAP_SHORTCUT, "Backup", GUEST_LEVEL_ALWAYS));
    for (int i = 0; i < GUEST_CAP_COUNT; i++) {
        const struct guest_capability_info *info = guest_capability_get(i);
        const char *key = info->key_kind == GUEST_KEY_NONE ? "" : info->key_kind == GUEST_KEY_HOST ? "example.com" :
                info->key_kind == GUEST_KEY_SCHEME ? "mailto" : "Backup";
        struct guest_decision decision = decide(i, key, 0);
        if (i == GUEST_CAP_INFO || i == GUEST_CAP_HAPTIC)
            CHECK(decision.verdict == GUEST_VERDICT_ALLOW);
        else
            CHECK(decision.verdict == GUEST_VERDICT_DENY && decision.reason == GUEST_REASON_SAFE_MODE);
    }
}

static void test_rates(void) {
    reset();
    for (int i = 0; i < 10; i++) {
        expect(GUEST_CAP_HAPTIC, "", 0, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
        guest_session_record(&session, GUEST_CAP_HAPTIC, "", true, false, GUEST_ANSWER_ONCE, 0);
    }
    expect(GUEST_CAP_HAPTIC, "", 0.05, GUEST_VERDICT_DENY, GUEST_REASON_RATE_LIMITED);
    expect(GUEST_CAP_HAPTIC, "", 0.11, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);

    for (int i = 0; i < 5; i++) {
        expect(GUEST_CAP_NOTIFY, "", 0, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
        guest_session_record(&session, GUEST_CAP_NOTIFY, "", true, false, GUEST_ANSWER_ONCE, 0);
    }
    expect(GUEST_CAP_NOTIFY, "", 60, GUEST_VERDICT_DENY, GUEST_REASON_RATE_LIMITED);
    expect(GUEST_CAP_NOTIFY, "", 121, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
    // A denied request consumes nothing.
    guest_session_record(&session, GUEST_CAP_NOTIFY, "", false, false, GUEST_ANSWER_DENY, 121);
    expect(GUEST_CAP_NOTIFY, "", 121, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);

    // Photos without the shutter: three at once, then one every 5 seconds;
    // every contact: three reads, then one a minute. Also at always.
    reset();
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_CAMERA_CAPTURE, GUEST_LEVEL_ALWAYS));
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_CONTACTS_LIST, GUEST_LEVEL_ALWAYS));
    for (int i = 0; i < 3; i++) {
        expect(GUEST_CAP_CAMERA_CAPTURE, "", 0, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
        guest_session_record(&session, GUEST_CAP_CAMERA_CAPTURE, "", true, false, GUEST_ANSWER_ONCE, 0);
    }
    expect(GUEST_CAP_CAMERA_CAPTURE, "", 4, GUEST_VERDICT_DENY, GUEST_REASON_RATE_LIMITED);
    expect(GUEST_CAP_CAMERA_CAPTURE, "", 5.5, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
    for (int i = 0; i < 3; i++) {
        expect(GUEST_CAP_CONTACTS_LIST, "", 0, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
        guest_session_record(&session, GUEST_CAP_CONTACTS_LIST, "", true, false, GUEST_ANSWER_ONCE, 0);
    }
    expect(GUEST_CAP_CONTACTS_LIST, "", 50, GUEST_VERDICT_DENY, GUEST_REASON_RATE_LIMITED);
    expect(GUEST_CAP_CONTACTS_LIST, "", 61, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);

    // Prompts: three in a burst, then one per 10 seconds.
    reset();
    const char *hosts[] = {"a.example", "b.example", "c.example", "d.example"};
    for (int i = 0; i < 3; i++) {
        expect(GUEST_CAP_PREVIEW_REMOTE, hosts[i], 0, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
        guest_session_record(&session, GUEST_CAP_PREVIEW_REMOTE, hosts[i], true, true, GUEST_ANSWER_ONCE, 0);
    }
    expect(GUEST_CAP_PREVIEW_REMOTE, hosts[3], 1, GUEST_VERDICT_DENY, GUEST_REASON_PROMPT_LIMIT);
    expect(GUEST_CAP_PREVIEW_REMOTE, hosts[3], 10.5, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
}

static void test_cooldown_and_dialogs(void) {
    reset();
    guest_session_record(&session, GUEST_CAP_SHORTCUT, "Backup", false, true, GUEST_ANSWER_DENY, 0);
    expect(GUEST_CAP_SHORTCUT, "Backup", 5, GUEST_VERDICT_DENY, GUEST_REASON_COOLDOWN);
    expect(GUEST_CAP_SHORTCUT, "Other", 5, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK);
    expect(GUEST_CAP_SHORTCUT, "Backup", 31, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK);
    guest_session_record(&session, GUEST_CAP_SHORTCUT, "Late", false, true, GUEST_ANSWER_TIMEOUT, 40);
    expect(GUEST_CAP_SHORTCUT, "Late", 41, GUEST_VERDICT_DENY, GUEST_REASON_COOLDOWN);
    // Cancelled commands and background denials start no cooldown.
    guest_session_record(&session, GUEST_CAP_SHORTCUT, "Bg", false, true, GUEST_ANSWER_UNAVAILABLE, 40);
    guest_session_record(&session, GUEST_CAP_SHORTCUT, "Sig", false, true, GUEST_ANSWER_CANCELLED, 40);
    expect(GUEST_CAP_SHORTCUT, "Bg", 60, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK);
    expect(GUEST_CAP_SHORTCUT, "Sig", 60, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK);

    reset();
    expect(GUEST_CAP_DIALOG, "", 0, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
    guest_session_dialog_begin(&session);
    expect(GUEST_CAP_DIALOG, "", 0, GUEST_VERDICT_DENY, GUEST_REASON_DIALOG_BUSY);
    guest_session_dialog_end(&session, true, 1);
    guest_session_dialog_begin(&session);
    guest_session_dialog_end(&session, true, 2);
    expect(GUEST_CAP_DIALOG, "", 3, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
    guest_session_dialog_begin(&session);
    guest_session_dialog_end(&session, true, 3);
    expect(GUEST_CAP_DIALOG, "", 4, GUEST_VERDICT_DENY, GUEST_REASON_DIALOG_BACKOFF);
    // Dialogs ended by a signal are not cancels, so a bucket bounds them too.
    reset();
    for (int i = 0; i < 5; i++) {
        expect(GUEST_CAP_DIALOG, "", 0, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
        guest_session_record(&session, GUEST_CAP_DIALOG, "", true, false, GUEST_ANSWER_ONCE, 0);
    }
    expect(GUEST_CAP_DIALOG, "", 0, GUEST_VERDICT_DENY, GUEST_REASON_RATE_LIMITED);
    expect(GUEST_CAP_DIALOG, "", 6.1, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
    reset();
    guest_session_dialog_begin(&session);
    guest_session_dialog_end(&session, true, 1);
    guest_session_dialog_begin(&session);
    guest_session_dialog_end(&session, true, 2);
    guest_session_dialog_begin(&session);
    guest_session_dialog_end(&session, true, 3);
    // The pause says how long it lasts (exit status 7 with the wait).
    CHECK(decide(GUEST_CAP_DIALOG, "", 4).retry_after > 58 && decide(GUEST_CAP_DIALOG, "", 4).retry_after <= 60);
    expect(GUEST_CAP_DIALOG, "", 63.5, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
    // Cancels spread over more than a minute do not trigger the pause.
    reset();
    for (int i = 0; i < 5; i++) {
        guest_session_dialog_begin(&session);
        guest_session_dialog_end(&session, true, 100 + 40.0 * i);
    }
    expect(GUEST_CAP_DIALOG, "", 300, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
    guest_session_dialog_end(&session, false, 300);
    CHECK(session.dialogs_open == 0);
}

static void test_auth(void) {
    reset();
    struct guest_policy *before = malloc(sizeof(*before)), *after = malloc(sizeof(*after));
    CHECK(before != NULL && after != NULL);
    guest_policy_defaults(before);
    *after = *before;
    CHECK(!guest_policy_change_needs_auth(before, after));
    after->safe_mode = true;
    CHECK(!guest_policy_change_needs_auth(before, after));
    CHECK(guest_policy_change_needs_auth(after, before));
    *after = *before;
    CHECK(guest_policy_set_level(after, GUEST_CAP_CLIPBOARD_READ, GUEST_LEVEL_ALWAYS));
    CHECK(guest_policy_change_needs_auth(before, after));
    CHECK(!guest_policy_change_needs_auth(after, before));
    *after = *before;
    // Every raise needs authentication, back from Off included; lowering never.
    CHECK(guest_policy_set_level(after, GUEST_CAP_LOCATION, GUEST_LEVEL_SESSION));
    CHECK(guest_policy_change_needs_auth(before, after));
    CHECK(!guest_policy_change_needs_auth(after, before));
    *after = *before;
    CHECK(guest_policy_set_level(after, GUEST_CAP_SHORTCUTS_RUN, GUEST_LEVEL_ALWAYS));
    CHECK(guest_policy_change_needs_auth(before, after));
    CHECK(!guest_policy_change_needs_auth(after, before));
    *after = *before;
    CHECK(guest_policy_set_level(after, GUEST_CAP_SHORTCUTS_LOCKED, GUEST_LEVEL_ALWAYS));
    CHECK(guest_policy_change_needs_auth(before, after));
    CHECK(!guest_policy_change_needs_auth(after, before));
    *after = *before;
    CHECK(guest_policy_set_level(after, GUEST_CAP_SHORTCUTS_JOBS, GUEST_LEVEL_ALWAYS));
    CHECK(guest_policy_change_needs_auth(before, after));
    CHECK(!guest_policy_change_needs_auth(after, before));
    *after = *before;
    CHECK(guest_policy_set_level(after, GUEST_CAP_INFO, GUEST_LEVEL_OFF));
    CHECK(!guest_policy_change_needs_auth(before, after));
    CHECK(guest_policy_change_needs_auth(after, before));
    *after = *before;
    CHECK(guest_policy_set_entry(after, GUEST_CAP_OPEN_SCHEME, "mailto", GUEST_LEVEL_ASK));
    CHECK(guest_policy_change_needs_auth(before, after));
    *after = *before;
    CHECK(guest_policy_set_entry(after, GUEST_CAP_OPEN_WEB, "blocked.example", GUEST_LEVEL_OFF));
    CHECK(!guest_policy_change_needs_auth(before, after));
    CHECK(guest_policy_change_needs_auth(after, before)); // removing a block
    *after = *before;
    CHECK(guest_policy_set_entry(after, GUEST_CAP_OPEN_WEB, "example.com", GUEST_LEVEL_ALWAYS));
    CHECK(guest_policy_change_needs_auth(before, after));
    *before = *after;
    CHECK(!guest_policy_change_needs_auth(before, after));
    CHECK(guest_policy_set_entry(after, GUEST_CAP_SHORTCUT, "Backup", GUEST_LEVEL_OFF));
    CHECK(!guest_policy_change_needs_auth(before, after));
    CHECK(guest_policy_set_entry(after, GUEST_CAP_SHORTCUT, "Backup", GUEST_LEVEL_ALWAYS));
    CHECK(guest_policy_change_needs_auth(before, after));
    free(before);
    free(after);

    reset();
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_AUTOMATION, GUEST_LEVEL_SESSION));
    struct guest_decision automation = decide(GUEST_CAP_AUTOMATION, "", 0);
    CHECK(automation.verdict == GUEST_VERDICT_PROMPT && automation.needs_auth && automation.offer_session);
    guest_session_record(&session, GUEST_CAP_AUTOMATION, "", true, true, GUEST_ANSWER_SESSION, 0);
    expect(GUEST_CAP_AUTOMATION, "", 1, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
}

struct url_case {
    const char *input;
    const char *canonical; // NULL: must be refused
    const char *host;
    enum guest_host_class host_class;
    bool idn;
};

static void test_urls(void) {
    static const struct url_case cases[] = {
        {"https://Example.COM/a b?q=1#f#g", "https://example.com/a%20b?q=1#f%23g", "example.com", GUEST_HOST_PUBLIC},
        {"HTTPS://EXAMPLE.COM", "https://example.com", "example.com", GUEST_HOST_PUBLIC},
        {"https://example.com:443/", "https://example.com/", "example.com", GUEST_HOST_PUBLIC},
        {"http://example.com:80", "http://example.com", "example.com", GUEST_HOST_PUBLIC},
        {"https://EXAMPLE.com.:8443/x", "https://example.com:8443/x", "example.com", GUEST_HOST_PUBLIC},
        {"https://example.com:/", "https://example.com/", "example.com", GUEST_HOST_PUBLIC},
        {"https://%65xample.com/", "https://example.com/", "example.com", GUEST_HOST_PUBLIC},
        {"https://ex%41mple.com", "https://example.com", "example.com", GUEST_HOST_PUBLIC},
        {"https://example.com/%zz%41", "https://example.com/%25zz%41", "example.com", GUEST_HOST_PUBLIC},
        {"https://example.com/p@th?a=[1]&b={2}|\\", "https://example.com/p@th?a=%5B1%5D&b=%7B2%7D%7C%5C",
            "example.com", GUEST_HOST_PUBLIC},
        {"https://host_name.example/", "https://host_name.example/", "host_name.example", GUEST_HOST_PUBLIC},
        // User information and look-alike authorities.
        {"https://good.com@evil.tld/", NULL},
        {"https://user:pass@example.com/", NULL},
        {"https://good.com%40evil.tld/", NULL},
        {"https://evil.tld\\@good.com/", NULL},
        {"https://evil.tld#@good.com", "https://evil.tld#@good.com", "evil.tld", GUEST_HOST_PUBLIC},
        {"https://evil.tld?@good.com", "https://evil.tld?@good.com", "evil.tld", GUEST_HOST_PUBLIC},
        {"https://evil.tld/@good.com", "https://evil.tld/@good.com", "evil.tld", GUEST_HOST_PUBLIC},
        // Schemes.
        {"%68ttps://example.com/", NULL},
        {"ht%74ps://example.com/", NULL},
        {"1http://example.com/", NULL},
        {"https:example.com", NULL},
        {"https:///path", NULL},
        {"//example.com/", NULL},
        {"/etc/passwd", NULL},
        {"example.com", NULL},
        {"averyveryveryveryveryveryverylongscheme://x", NULL},
        {"mailto:someone@example.com?subject=Hi there", "mailto:someone@example.com?subject=Hi%20there", "",
            GUEST_HOST_NONE},
        {"obsidian://open?vault=My%20Vault", "obsidian://open?vault=My%20Vault", "open", GUEST_HOST_NONE},
        {"JavaScript:alert(1)", "javascript:alert(1)", "", GUEST_HOST_NONE},
        {"myapp://User:x@host", NULL},
        // International names become punycode; look-alikes stay visible.
        {"https://b\xc3\xbc" "cher.de/", "https://xn--bcher-kva.de/", "xn--bcher-kva.de", GUEST_HOST_PUBLIC, true},
        {"https://\xd0\xb0\xd1\x80\xd1\x80\xd3\x8f\xd0\xb5.com/", "https://xn--80ak6aa92e.com/", "xn--80ak6aa92e.com",
            GUEST_HOST_PUBLIC, true},
        {"https://xn--80ak6aa92e.com/", "https://xn--80ak6aa92e.com/", "xn--80ak6aa92e.com", GUEST_HOST_PUBLIC, true},
        {"https://\xe4\xbe\x8b\xe3\x81\x88.\xe3\x83\x86\xe3\x82\xb9\xe3\x83\x88/",
            "https://xn--r8jz45g.xn--zckzah/", "xn--r8jz45g.xn--zckzah", GUEST_HOST_PUBLIC, true},
        {"https://ma%C3%B1ana.example/", "https://xn--maana-pta.example/", "xn--maana-pta.example",
            GUEST_HOST_PUBLIC, true},
        {"https://\xe2\x98\x83.net", "https://xn--n3h.net", "xn--n3h.net", GUEST_HOST_PUBLIC, true},
        {"https://example\xe3\x80\x82" "com/", "https://example.com/", "example.com", GUEST_HOST_PUBLIC},
        {"https://exa\xe2\x80\xaemple.com/", NULL},
        {"https://exa\xe2\x80\x8bmple.com/", NULL},
        {"https://exa\xc2\xa0mple.com/", NULL},
        {"https://exa%E2%80%AEmple.com/", NULL},
        {"https://bad\xff.com/", NULL},
        {"https://example.com/\xe2\x80\xaetxt.exe", "https://example.com/%E2%80%AEtxt.exe", "example.com",
            GUEST_HOST_PUBLIC},
        // Hosts that are not names.
        {"https://a..b.com/", NULL},
        {"https://.example.com/", NULL},
        {"https://%2e%2e/", NULL},
        {"https://exa%mple.com/", NULL},
        {"https://exa mple.com/", NULL},
        {"https://example.com:99999/", NULL},
        {"https://example.com:8a/", NULL},
        // Numeric IPv4 forms are read as browsers read them.
        {"http://2130706433/", "http://127.0.0.1/", "127.0.0.1", GUEST_HOST_LOOPBACK},
        {"http://0x7f.1/", "http://127.0.0.1/", "127.0.0.1", GUEST_HOST_LOOPBACK},
        {"http://0177.0.0.1:8000/", "http://127.0.0.1:8000/", "127.0.0.1", GUEST_HOST_LOOPBACK},
        {"http://127.1/", "http://127.0.0.1/", "127.0.0.1", GUEST_HOST_LOOPBACK},
        {"http://0/", "http://0.0.0.0/", "0.0.0.0", GUEST_HOST_LOOPBACK},
        {"http://192.168.1.20/", "http://192.168.1.20/", "192.168.1.20", GUEST_HOST_PRIVATE},
        {"http://256.1.1.1/", NULL},
        {"http://1.2.3.4.5/", NULL},
        {"http://08.1.1.1/", NULL},
        {"http://example.123/", NULL},
        {"http://[::1]:8080/x", "http://[::1]:8080/x", "[::1]", GUEST_HOST_LOOPBACK},
        {"http://[0:0::1]/", "http://[::1]/", "[::1]", GUEST_HOST_LOOPBACK},
        {"http://[::FFFF:127.0.0.1]/", "http://[::ffff:127.0.0.1]/", "[::ffff:127.0.0.1]", GUEST_HOST_LOOPBACK},
        {"http://[fe80::1%25en0]/", NULL},
        {"http://[::1/", NULL},
        {"http://[::1]x/", NULL},
        {"http://localhost./", "http://localhost/", "localhost", GUEST_HOST_LOOPBACK},
        {"http://app.localhost:3000/", "http://app.localhost:3000/", "app.localhost", GUEST_HOST_PUBLIC},
        {"http://printer.local/", "http://printer.local/", "printer.local", GUEST_HOST_PRIVATE},
        {"http://nas/", "http://nas/", "nas", GUEST_HOST_PRIVATE},
        // Controls are refused rather than encoded.
        {"https://example.com/\nx", NULL},
        {"https://example.com/\tx", NULL},
        {"https://example.com/\x7f", NULL},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct guest_url url;
        const char *error = NULL;
        bool ok = guest_url_parse(cases[i].input, &url, &error);
        if (ok != (cases[i].canonical != NULL) || (ok && (strcmp(url.canonical, cases[i].canonical) != 0 ||
                strcmp(url.host, cases[i].host) != 0 || url.host_class != cases[i].host_class ||
                url.idn != cases[i].idn))) {
            fprintf(stderr, "URL case %zu %s: ok=%d canonical=%s host=%s class=%d idn=%d error=%s\n", i,
                    cases[i].input, ok, ok ? url.canonical : "-", ok ? url.host : "-", ok ? (int) url.host_class : -1,
                    ok ? url.idn : -1, error ? error : "-");
            exit(1);
        }
        CHECK(ok || (error != NULL && error[0] != '\0'));
        checks++;
    }

    // Length limits, before and after percent-encoding.
    char *text = malloc(GUEST_URL_MAX + 16);
    CHECK(text != NULL);
    strcpy(text, "https://example.com/");
    memset(text + 20, 'a', GUEST_URL_MAX - 100);
    text[GUEST_URL_MAX - 80] = '\0';
    struct guest_url url;
    CHECK(guest_url_parse(text, &url, NULL) && strlen(url.canonical) == strlen(text));
    memset(text + 20, 'a', GUEST_URL_MAX - 10);
    text[GUEST_URL_MAX + 10] = '\0';
    CHECK(!guest_url_parse(text, &url, NULL));
    strcpy(text, "https://example.com/");
    memset(text + 20, ' ', 3000);
    text[3020] = '\0';
    CHECK(!guest_url_parse(text, &url, NULL));
    free(text);
    CHECK(!guest_url_parse(NULL, &url, NULL));

    CHECK(guest_scheme_hard_denied("JavaScript") && guest_scheme_hard_denied("itms-services") &&
            guest_scheme_hard_denied("shortcuts") && guest_scheme_hard_denied("termios") &&
            !guest_scheme_hard_denied("mailto"));
    static const struct { const char *host; enum guest_host_class host_class; } classes[] = {
        {"10.1.2.3", GUEST_HOST_PRIVATE}, {"172.16.0.1", GUEST_HOST_PRIVATE}, {"172.31.255.1", GUEST_HOST_PRIVATE},
        {"172.32.0.1", GUEST_HOST_PUBLIC}, {"100.64.0.1", GUEST_HOST_PRIVATE}, {"100.128.0.1", GUEST_HOST_PUBLIC},
        {"169.254.10.10", GUEST_HOST_PRIVATE}, {"8.8.8.8", GUEST_HOST_PUBLIC}, {"127.255.0.1", GUEST_HOST_LOOPBACK},
        {"[fd00::1]", GUEST_HOST_PRIVATE}, {"[fe80::1]", GUEST_HOST_PRIVATE}, {"[2001:db8::1]", GUEST_HOST_PUBLIC},
        {"[::]", GUEST_HOST_LOOPBACK}, {"[::ffff:10.0.0.1]", GUEST_HOST_PRIVATE}, {"box.tail1234.ts.net", GUEST_HOST_PRIVATE},
        {"localhost.example.com", GUEST_HOST_PUBLIC}, {"", GUEST_HOST_NONE},
    };
    for (size_t i = 0; i < sizeof(classes) / sizeof(classes[0]); i++) {
        if (guest_host_classify(classes[i].host) != classes[i].host_class) {
            fprintf(stderr, "class of %s: %d\n", classes[i].host, guest_host_classify(classes[i].host));
            exit(1);
        }
        checks++;
    }
}

// Review findings 8, 10, 12 and 16: label lengths at the buffer edge, case
// folding, the session offer, and the retry time of rate limits.
static void test_review_findings(void) {
    struct guest_url url;
    char text[600], label[300];
    static const size_t lengths[] = {62, 63, 64, 255, 256, 257, 300};
    for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
        for (int non_ascii = 0; non_ascii < 2; non_ascii++) {
            size_t used = 0;
            for (size_t j = 0; j < lengths[i] && used + 3 < sizeof(label); j++) {
                if (non_ascii && j == 0) {
                    label[used++] = (char) 0xc3;
                    label[used++] = (char) 0xbc;
                } else {
                    label[used++] = 'a';
                }
            }
            label[used] = '\0';
            snprintf(text, sizeof(text), "https://%s.com/", label);
            bool ok = guest_url_parse(text, &url, NULL);
            // ASCII labels pass up to 63 characters; the encoded form of the
            // non-ASCII ones has to fit 63 as well.
            CHECK(ok == (lengths[i] <= 63 && (!non_ascii || lengths[i] <= 55)));
        }
    }
    CHECK(guest_url_parse("https://B\xc3\x9c" "CHER.de/", &url, NULL) && strcmp(url.host, "xn--bcher-kva.de") == 0);
    CHECK(guest_url_parse("https://\xef\xbd\x85xample.com/", &url, NULL) && strcmp(url.host, "example.com") == 0);
    CHECK(guest_url_parse("https://\xd0\x9f\xd0\xa0\xd0\x98\xd0\x9c\xd0\x95\xd0\xa0.com/", &url, NULL) &&
            strcmp(url.host, "xn--e1afmkfd.com") == 0);
    CHECK(!guest_url_parse("https://bu\xcc\x88" "cher.de/", &url, NULL));      // decomposed
    CHECK(!guest_url_parse("https://\xc4\xb0stanbul.example/", &url, NULL));   // dotted capital I
    CHECK(!guest_url_parse("https://exa\xef\xb8\x8fmple.com/", &url, NULL));  // variation selector
    CHECK(guest_host_classify("localhost") == GUEST_HOST_LOOPBACK);
    CHECK(guest_host_classify("evil.localhost") == GUEST_HOST_PUBLIC);
    static const char *const installers[] = {"apple-magnifier", "itms-beta", "esign", "scarlet", "feather", "ksign",
        "gbox", "altstore-classic"};
    for (size_t i = 0; i < sizeof(installers) / sizeof(installers[0]); i++)
        CHECK(guest_scheme_hard_denied(installers[i]));

    reset();
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_SPEECH, GUEST_LEVEL_ASK));
    CHECK(!decide(GUEST_CAP_SPEECH, "", 0).offer_session);
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_SPEECH, GUEST_LEVEL_SESSION));
    CHECK(decide(GUEST_CAP_SPEECH, "", 0).offer_session);
    guest_session_record(&session, GUEST_CAP_SPEECH, "", true, true, GUEST_ANSWER_SESSION, 0);
    expect(GUEST_CAP_SPEECH, "", 1, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
    CHECK(guest_policy_set_entry(&policy, GUEST_CAP_OPEN_WEB, "a.example", GUEST_LEVEL_ALWAYS));
    guest_session_record(&session, GUEST_CAP_OPEN_WEB, "a.example", true, false, GUEST_ANSWER_ONCE, 10);
    struct guest_decision limited = decide(GUEST_CAP_OPEN_WEB, "a.example", 11);
    CHECK(limited.reason == GUEST_REASON_RATE_LIMITED && limited.retry_after > 1.9 && limited.retry_after < 2.1);
    for (int i = 0; i < 3; i++)
        guest_session_record(&session, GUEST_CAP_SHORTCUT, "x", false, true, GUEST_ANSWER_ONCE, 20);
    limited = decide(GUEST_CAP_SHORTCUT, "y", 20);
    CHECK(limited.reason == GUEST_REASON_PROMPT_LIMIT && limited.retry_after > 9.9 && limited.retry_after < 10.1);
}

static void expect_escape(const char *input, size_t max, const char *want) {
    char *got = guest_display_escape(input, max);
    if (got == NULL || strcmp(got, want) != 0) {
        fprintf(stderr, "escape: got \"%s\", want \"%s\"\n", got ? got : "(null)", want);
        exit(1);
    }
    free(got);
    checks++;
}

static void test_escape(void) {
    expect_escape("plain text", 100, "plain text");
    expect_escape("", 100, "");
    expect_escape(NULL, 100, "");
    expect_escape("a\xe2\x80\xae" "fdp.exe", 100, "a\\u{202E}fdp.exe");
    expect_escape("x\xe2\x81\xa6y\xe2\x81\xa9", 100, "x\\u{2066}y\\u{2069}");
    expect_escape("zero\xe2\x80\x8bwidth\xef\xbb\xbf", 100, "zero\\u{200B}width\\u{FEFF}");
    expect_escape("\x1b[31mred\r\n", 100, "\\u{001B}[31mred\\u{000D}\\u{000A}");
    expect_escape("c1\xc2\x9b", 100, "c1\\u{009B}");
    expect_escape("tag\xf3\xa0\x81\x81", 100, "tag\\u{E0041}");
    expect_escape("back\\slash", 100, "back\\\\slash");
    expect_escape("bad\xff byte", 100, "bad\\xFF byte");
    expect_escape("\xc0\xaf", 100, "\\xC0\\xAF");
    expect_escape("\xed\xa0\x80", 100, "\\xED\\xA0\\x80");
    expect_escape("\xe2\x82", 100, "\\xE2\\x82");
    expect_escape("\xe4\xbe\x8b\xe3\x81\x88 \xf0\x9f\x91\x8d caf\xc3\xa9", 100,
            "\xe4\xbe\x8b\xe3\x81\x88 \xf0\x9f\x91\x8d caf\xc3\xa9");
    char long_text[1001];
    memset(long_text, 'a', 1000);
    long_text[1000] = '\0';
    long_text[0] = 'B';
    long_text[999] = 'E';
    expect_escape(long_text, 21, "Baaaaaaaaa\xe2\x80\xa6" "aaaaaaaaaE");
    expect_escape("abcdef", 6, "abcdef");
    expect_escape("abcdefg", 6, "ab\xe2\x80\xa6" "efg");
    // Truncation never splits an escape or a multi-byte character.
    // Escapes count with their width, so a cut never shows more than asked.
    expect_escape("\xe2\x80\xae\xe2\x80\xae\xe2\x80\xae\xe2\x80\xae\xe2\x80\xae\xe2\x80\xae", 21,
            "\\u{202E}\xe2\x80\xa6\\u{202E}");
    // Unusual spaces are escaped and runs of spaces shown as one.
    expect_escape("a\xc2\xa0" "b\xe3\x80\x80" "c\xe2\xa0\x80" "d", 100, "a\\u{00A0}b\\u{3000}c\\u{2800}d");
    expect_escape("Verified          by Termios", 100, "Verified by Termios");
    expect_escape("\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9\xc3\xa9", 3, "\xc3\xa9\xe2\x80\xa6\xc3\xa9");
}

// A page that moves itself (termios web, termios preview): the capability and
// key the destination needs, and that a local page cannot reach a remote site
// without the remote consent.
static void test_navigation(void) {
    enum guest_capability capability = GUEST_CAP_COUNT;
    char key[GUEST_POLICY_KEY_MAX];
    CHECK(guest_navigation_needs("https://Example.COM/a?b", true, &capability, key, sizeof(key)) ==
          GUEST_NAVIGATION_CHECK);
    CHECK(capability == GUEST_CAP_PREVIEW_REMOTE && strcmp(key, "example.com") == 0);
    CHECK(guest_navigation_needs("http://127.0.0.1:8000/", true, &capability, key, sizeof(key)) ==
          GUEST_NAVIGATION_CHECK);
    CHECK(capability == GUEST_CAP_PREVIEW_LOOPBACK && strcmp(key, "") == 0);
    CHECK(guest_navigation_needs("https://example.com/", false, &capability, key, sizeof(key)) ==
          GUEST_NAVIGATION_CHECK);
    CHECK(capability == GUEST_CAP_WEB_REMOTE && strcmp(key, "example.com") == 0);
    CHECK(guest_navigation_needs("http://localhost/", false, &capability, key, sizeof(key)) ==
          GUEST_NAVIGATION_CHECK);
    CHECK(capability == GUEST_CAP_WEB_LOCAL);
    CHECK(guest_navigation_needs("about:blank", true, &capability, key, sizeof(key)) == GUEST_NAVIGATION_FREE);
    CHECK(guest_navigation_needs("javascript:alert(1)", true, &capability, key, sizeof(key)) ==
          GUEST_NAVIGATION_REFUSE);
    CHECK(guest_navigation_needs("data:text/html,x", true, &capability, key, sizeof(key)) ==
          GUEST_NAVIGATION_REFUSE);
    CHECK(guest_navigation_needs("file:///etc/passwd", true, &capability, key, sizeof(key)) ==
          GUEST_NAVIGATION_REFUSE);
    CHECK(guest_navigation_needs("https://user@example.com/", true, &capability, key, sizeof(key)) ==
          GUEST_NAVIGATION_REFUSE);
    CHECK(guest_navigation_needs(NULL, true, &capability, key, sizeof(key)) == GUEST_NAVIGATION_REFUSE);

    // With the defaults, a local page (preview.local is always) moving to a
    // remote site is not allowed now: preview.remote would ask, and a
    // navigation never asks. After the user allowed that host for the
    // session, it is.
    reset();
    CHECK(guest_navigation_needs("http://127.0.0.1:8000/", true, &capability, key, sizeof(key)) ==
          GUEST_NAVIGATION_CHECK);
    expect(capability, key, 0, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
    CHECK(guest_navigation_needs("https://bank.example/api", true, &capability, key, sizeof(key)) ==
          GUEST_NAVIGATION_CHECK);
    expect(capability, key, 0, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
    guest_session_record(&session, capability, key, true, true, GUEST_ANSWER_SESSION, 1);
    expect(capability, key, 2, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
    // The grant was for previews: termios web still needs its own.
    CHECK(guest_navigation_needs("https://bank.example/api", false, &capability, key, sizeof(key)) ==
          GUEST_NAVIGATION_CHECK);
    expect(capability, key, 3, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
}

#ifndef GUEST_POLICY_PASSWORD_ROUTE
// Before guest_policy_password_route, sudo and the doas rule followed the
// effective level of admin, which safe mode turns Off.
#define guest_policy_password_route(p) (guest_policy_effective_level((p), GUEST_CAP_ADMIN) == GUEST_LEVEL_OFF)
#endif

// The Linux password makes a user root only with admin set to Off, never in
// safe mode (which reads every capability as Off).
static void test_password_route(void) {
    reset();
    CHECK(!guest_policy_password_route(&policy));
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_ADMIN, GUEST_LEVEL_OFF));
    CHECK(guest_policy_password_route(&policy));
    policy.safe_mode = true;
    CHECK(!guest_policy_password_route(&policy));
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_ADMIN, GUEST_LEVEL_ASK));
    CHECK(!guest_policy_password_route(&policy));
    policy.safe_mode = false;
    CHECK(!guest_policy_password_route(&policy));
}

// sudo has no "once per session": each command is approved on its own, and a
// stored "session" level reads as "ask". A session answer recorded anyway
// covers nothing, with a scope or without.
static void test_admin_scope(void) {
    reset();
    CHECK(!(guest_capability_get(GUEST_CAP_ADMIN)->levels & GUEST_LEVEL_BIT(GUEST_LEVEL_SESSION)));
    CHECK(!guest_policy_set_level(&policy, GUEST_CAP_ADMIN, GUEST_LEVEL_SESSION));
    CHECK(policy.levels[GUEST_CAP_ADMIN] == GUEST_LEVEL_ASK);
    struct guest_decision d = decide(GUEST_CAP_ADMIN, "", 1);
    CHECK(d.verdict == GUEST_VERDICT_PROMPT && d.needs_auth && !d.offer_session);
    guest_session_record(&session, GUEST_CAP_ADMIN, "", true, true, GUEST_ANSWER_SESSION, 1);
    d = decide(GUEST_CAP_ADMIN, "", 2);
    CHECK(d.verdict == GUEST_VERDICT_PROMPT && d.needs_auth && !d.offer_session);
#ifdef GUEST_SCOPE_MAX
    const char *tab = "tty 136:0 sid 12";
    d = guest_policy_decide_scoped(&policy, &session, GUEST_CAP_ADMIN, "", "", tab, 3);
    CHECK(d.verdict == GUEST_VERDICT_PROMPT && d.needs_auth && !d.offer_session);
    guest_session_record_scoped(&session, GUEST_CAP_ADMIN, "", "", tab, true, true, GUEST_ANSWER_SESSION, 3);
    d = guest_policy_decide_scoped(&policy, &session, GUEST_CAP_ADMIN, "", "", tab, 4);
    CHECK(d.verdict == GUEST_VERDICT_PROMPT && d.needs_auth);
    // Other capabilities keep one grant for every program.
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_CLIPBOARD_READ, GUEST_LEVEL_SESSION));
    guest_session_record(&session, GUEST_CAP_CLIPBOARD_READ, "", true, true, GUEST_ANSWER_SESSION, 8);
    d = guest_policy_decide_scoped(&policy, &session, GUEST_CAP_CLIPBOARD_READ, "", "", tab, 9);
    CHECK(d.verdict == GUEST_VERDICT_ALLOW);
#endif
}

// sudo (confirm_only): a refusal of any kind refuses that one command; it
// leaves no hold and no cooldown, and the prompt offers nothing beyond the
// one use. The prompt rate limit still applies.
static void test_confirm_only(void) {
    reset();
    for (int c = 0; c < GUEST_CAP_COUNT; c++)
        CHECK(guest_capability_get((enum guest_capability) c)->confirm_only == (c == GUEST_CAP_ADMIN));
    const char *tab = "tty 136:0 sid 12";
    struct guest_decision d = guest_policy_decide_scoped(&policy, &session, GUEST_CAP_ADMIN, "", "", tab, 1);
    CHECK(d.verdict == GUEST_VERDICT_PROMPT && d.needs_auth);
    CHECK(!d.offer_session && !d.offer_hold && !d.offer_always);
    const enum guest_answer refusals[] = {GUEST_ANSWER_DENY, GUEST_ANSWER_HOLD, GUEST_ANSWER_TIMEOUT,
            GUEST_ANSWER_AUTH_FAILED, GUEST_ANSWER_CANCELLED};
    for (size_t i = 0; i < sizeof(refusals) / sizeof(refusals[0]); i++) {
        reset();
        guest_session_record_scoped(&session, GUEST_CAP_ADMIN, "", "", tab, false, true, refusals[i], 1);
        CHECK(session.grant_count == 0);
        CHECK(!guest_session_has_hold(&session, GUEST_CAP_ADMIN, "", 2));
        for (unsigned j = 0; j < GUEST_SESSION_COOLDOWNS; j++)
            CHECK(session.cooldowns[j].until == 0);
        d = guest_policy_decide_scoped(&policy, &session, GUEST_CAP_ADMIN, "", "", tab, 1.5);
        CHECK(d.verdict == GUEST_VERDICT_PROMPT && d.reason == GUEST_REASON_ASK);
    }
    // The same for a program on the host bus, with a requester.
    reset();
    guest_session_record_for(&session, GUEST_CAP_ADMIN, "", "exe:/usr/bin/x", false, true, GUEST_ANSWER_DENY, 1);
    CHECK(guest_policy_decide_for(&policy, &session, GUEST_CAP_ADMIN, "", "exe:/usr/bin/x", 1.5).verdict ==
            GUEST_VERDICT_PROMPT);
    // Prompts stay rate limited: three at once, then one every 10 s.
    reset();
    double t = 1;
    for (int i = 0; i < 3; i++, t += 0.1) {
        CHECK(guest_policy_decide_scoped(&policy, &session, GUEST_CAP_ADMIN, "", "", tab, t).verdict ==
                GUEST_VERDICT_PROMPT);
        guest_session_record_scoped(&session, GUEST_CAP_ADMIN, "", "", tab, false, true, GUEST_ANSWER_DENY, t);
    }
    d = guest_policy_decide_scoped(&policy, &session, GUEST_CAP_ADMIN, "", "", tab, t);
    CHECK(d.verdict == GUEST_VERDICT_DENY && d.reason == GUEST_REASON_PROMPT_LIMIT && d.retry_after > 0);
    // An approval grants nothing beyond the one command.
    reset();
    guest_session_record_scoped(&session, GUEST_CAP_ADMIN, "", "", tab, true, true, GUEST_ANSWER_ALWAYS, 1);
    CHECK(session.grant_count == 0);
    CHECK(policy.levels[GUEST_CAP_ADMIN] == GUEST_LEVEL_ASK);
    CHECK(guest_policy_decide_scoped(&policy, &session, GUEST_CAP_ADMIN, "", "", tab, 2).verdict ==
            GUEST_VERDICT_PROMPT);
    // Other capabilities keep their cooldown after a Deny.
    reset();
    guest_session_record(&session, GUEST_CAP_SENSOR, "", false, true, GUEST_ANSWER_DENY, 0);
    expect(GUEST_CAP_SENSOR, "", 1, GUEST_VERDICT_DENY, GUEST_REASON_COOLDOWN);
}

// "Always Allow" on a prompt: the change Settings offers, only where the
// capability or its list allows ALWAYS.
static void test_always_allow(void) {
    reset();
    CHECK(strcmp(guest_answer_text(GUEST_ANSWER_ALWAYS), "always allowed by the user") == 0);
    for (int c = 0; c < GUEST_CAP_COUNT; c++) {
        enum guest_capability capability = (enum guest_capability) c;
        const struct guest_capability_info *info = guest_capability_get(capability);
        enum guest_always_change change = guest_policy_always_change(capability, "");
        bool level_ok = info->key_kind == GUEST_KEY_NONE && (info->levels & GUEST_LEVEL_BIT(GUEST_LEVEL_ALWAYS)) &&
                !info->auth_every_use && !info->confirm_only && !info->session_scoped;
        CHECK(change == (level_ok ? GUEST_ALWAYS_LEVEL : GUEST_ALWAYS_NONE));
        struct guest_policy changed = policy;
        CHECK(guest_policy_set_always(&changed, capability, "") == level_ok);
        if (level_ok) {
            CHECK(changed.levels[c] == GUEST_LEVEL_ALWAYS);
            // Settings asks for authentication for this change.
            if (policy.levels[c] != GUEST_LEVEL_ALWAYS)
                CHECK(guest_policy_change_needs_auth(&policy, &changed));
            // Only that level changed.
            changed.levels[c] = policy.levels[c];
            CHECK(memcmp(&changed, &policy, sizeof(policy)) == 0);
        } else {
            CHECK(memcmp(&changed, &policy, sizeof(policy)) == 0);
        }
        // A prompt offers it exactly then.
        struct guest_policy saved = policy;
        if (info->key_kind == GUEST_KEY_NONE && !info->list_only &&
                guest_policy_set_level(&policy, capability, GUEST_LEVEL_ASK)) {
            guest_session_reset(&session);
            struct guest_decision d = decide(capability, "", 0);
            CHECK(d.verdict == GUEST_VERDICT_PROMPT && d.offer_always == level_ok);
        }
        policy = saved;
    }
    // Never sudo, whatever is stored.
    struct guest_policy admin = policy;
    CHECK(guest_policy_always_change(GUEST_CAP_ADMIN, "") == GUEST_ALWAYS_NONE);
    CHECK(!guest_policy_set_always(&admin, GUEST_CAP_ADMIN, ""));
    CHECK(admin.levels[GUEST_CAP_ADMIN] == GUEST_LEVEL_ASK);
    CHECK(!decide(GUEST_CAP_ADMIN, "", 0).offer_always);
    CHECK(guest_policy_always_change(GUEST_CAP_SSH_KEY, "") == GUEST_ALWAYS_NONE);
    CHECK(guest_policy_always_change(GUEST_CAP_SSH_SIGN, "") == GUEST_ALWAYS_NONE);
    CHECK(guest_policy_always_change(GUEST_CAP_INSTALL, "") == GUEST_ALWAYS_NONE);
    // Not in safe mode.
    struct guest_policy safe = policy;
    safe.safe_mode = true;
    CHECK(!guest_policy_set_always(&safe, GUEST_CAP_CLIPBOARD_READ, ""));

    // Allow-lists: an ALWAYS entry for this target only, as Settings offers.
    reset();
    CHECK(guest_policy_always_change(GUEST_CAP_OPEN_WEB, "example.com") == GUEST_ALWAYS_ENTRY);
    CHECK(guest_policy_always_change(GUEST_CAP_OPEN_WEB, "") == GUEST_ALWAYS_NONE);
    CHECK(guest_policy_always_change(GUEST_CAP_OPEN_WEB, "EXAMPLE.com") == GUEST_ALWAYS_NONE); // not canonical
    CHECK(guest_policy_always_change(GUEST_CAP_SENSOR, "example.com") == GUEST_ALWAYS_NONE);
    struct decision_case { enum guest_capability capability; const char *key; } lists[] = {
        {GUEST_CAP_OPEN_WEB, "example.com"}, {GUEST_CAP_PREVIEW_REMOTE, "example.com"},
        {GUEST_CAP_WEB_REMOTE, "example.com"}, {GUEST_CAP_DOWNLOAD, "example.com"},
        {GUEST_CAP_SHORTCUT, "Morning"}, {GUEST_CAP_OPEN_SCHEME, "mailto"},
    };
    for (size_t i = 0; i < sizeof(lists) / sizeof(lists[0]); i++) {
        reset();
        enum guest_capability capability = lists[i].capability;
        const char *key = lists[i].key;
        if (guest_capability_get(capability)->list_only)
            CHECK(guest_policy_set_entry(&policy, capability, key, GUEST_LEVEL_ASK));
        struct guest_decision d = decide(capability, key, 0);
        CHECK(d.verdict == GUEST_VERDICT_PROMPT && d.offer_always);
        uint8_t level = policy.levels[capability];
        struct guest_policy changed = policy;
        CHECK(guest_policy_set_always(&changed, capability, key));
        CHECK(guest_policy_change_needs_auth(&policy, &changed));
        CHECK(guest_policy_entry_level(&changed, capability, key) == GUEST_LEVEL_ALWAYS);
        CHECK(changed.levels[capability] == level);
        policy = changed;
        expect(capability, key, 1, GUEST_VERDICT_ALLOW, GUEST_REASON_ALWAYS);
        // Other targets still ask (or, list-only, stay refused).
        const char *other = capability == GUEST_CAP_SHORTCUT ? "Evening" :
                capability == GUEST_CAP_OPEN_SCHEME ? "sms" : "example.org";
        CHECK(decide(capability, other, 1).verdict != GUEST_VERDICT_ALLOW);
    }
    // Never for a scheme no setting can allow.
    CHECK(guest_policy_always_change(GUEST_CAP_OPEN_SCHEME, "shortcuts") == GUEST_ALWAYS_NONE);
    CHECK(guest_policy_always_change(GUEST_CAP_OPEN_SCHEME, "https") == GUEST_ALWAYS_NONE);
    // A full list refuses the change.
    reset();
    char host[32];
    for (int i = 0; i < GUEST_POLICY_LIST_MAX; i++) {
        snprintf(host, sizeof(host), "h%d.example.com", i);
        CHECK(guest_policy_set_entry(&policy, GUEST_CAP_OPEN_WEB, host, GUEST_LEVEL_OFF));
    }
    CHECK(!guest_policy_set_always(&policy, GUEST_CAP_OPEN_WEB, "example.com"));

    // An ALWAYS host entry does not cover a page with the saved sign-ins:
    // that request asks, with no Always Allow; without them it is allowed.
    const enum guest_capability signed_in[] = {GUEST_CAP_WEB_REMOTE, GUEST_CAP_PREVIEW_REMOTE};
    for (size_t i = 0; i < sizeof(signed_in) / sizeof(signed_in[0]); i++) {
        reset();
        CHECK(guest_policy_set_always(&policy, signed_in[i], "github.com"));
        struct guest_decision d = guest_policy_decide_signed_in(&policy, &session, signed_in[i], "github.com", "", "",
                false, 1);
        CHECK(d.verdict == GUEST_VERDICT_ALLOW && d.reason == GUEST_REASON_ALWAYS);
        d = guest_policy_decide_signed_in(&policy, &session, signed_in[i], "github.com", "", "", true, 1);
        CHECK(d.verdict == GUEST_VERDICT_PROMPT && d.reason == GUEST_REASON_ASK && !d.offer_always);
        // Other hosts are offered no Always Allow either.
        d = guest_policy_decide_signed_in(&policy, &session, signed_in[i], "example.org", "", "", true, 1);
        CHECK(d.verdict == GUEST_VERDICT_PROMPT && !d.offer_always);
        CHECK(decide(signed_in[i], "example.org", 1).offer_always);
    }
}

static void give(enum guest_capability capability, const char *key) {
    guest_session_record(&session, capability, key, true, true, GUEST_ANSWER_SESSION, 0);
}

// Takes the policy in force to a changed copy, as saving a setting does.
static bool change(const struct guest_policy *to) {
    bool changed = guest_session_policy_changed(&session, &policy, to);
    policy = *to;
    return changed;
}

// A changed setting ends the grants it is about, and no others.
static void test_changed_settings(void) {
    static struct guest_policy next;
    const enum guest_level between[] = {GUEST_LEVEL_OFF, GUEST_LEVEL_ASK};
    for (size_t i = 0; i < sizeof(between) / sizeof(between[0]); i++) {
        reset();
        give(GUEST_CAP_CLIPBOARD_READ, "");
        give(GUEST_CAP_OPEN_WEB, "example.com");
        next = policy;
        CHECK(!change(&next));
        expect(GUEST_CAP_CLIPBOARD_READ, "", 1, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
        CHECK(guest_policy_set_level(&next, GUEST_CAP_CLIPBOARD_READ, between[i]));
        CHECK(change(&next));
        CHECK(guest_policy_set_level(&next, GUEST_CAP_CLIPBOARD_READ, GUEST_LEVEL_SESSION));
        CHECK(change(&next));
        expect(GUEST_CAP_CLIPBOARD_READ, "", 2, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
        expect(GUEST_CAP_OPEN_WEB, "example.com", 60, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
    }
    // One host blocked and unblocked.
    reset();
    give(GUEST_CAP_OPEN_WEB, "example.com");
    give(GUEST_CAP_OPEN_WEB, "example.org");
    give(GUEST_CAP_DOWNLOAD, "example.com");
    next = policy;
    CHECK(guest_policy_set_entry(&next, GUEST_CAP_OPEN_WEB, "example.com", GUEST_LEVEL_OFF));
    CHECK(change(&next));
    CHECK(guest_policy_remove_entry(&next, GUEST_CAP_OPEN_WEB, "example.com"));
    CHECK(change(&next));
    expect(GUEST_CAP_OPEN_WEB, "example.com", 60, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK_SESSION);
    expect(GUEST_CAP_OPEN_WEB, "example.org", 60, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
    expect(GUEST_CAP_DOWNLOAD, "example.com", 60, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
    // "Deny for now" ends with the setting too; a lasting grant stays.
    reset();
    guest_session_record(&session, GUEST_CAP_CLIPBOARD_READ, "", false, true, GUEST_ANSWER_HOLD, 0);
    guest_session_add_grant(&session, GUEST_CAP_DOWNLOAD, "example.com", 0, true);
    next = policy;
    CHECK(guest_policy_set_level(&next, GUEST_CAP_CLIPBOARD_READ, GUEST_LEVEL_ASK));
    CHECK(guest_policy_set_level(&next, GUEST_CAP_DOWNLOAD, GUEST_LEVEL_OFF));
    CHECK(change(&next));
    expect(GUEST_CAP_CLIPBOARD_READ, "", 1, GUEST_VERDICT_PROMPT, GUEST_REASON_ASK);
    CHECK(guest_policy_set_level(&next, GUEST_CAP_DOWNLOAD, GUEST_LEVEL_SESSION));
    CHECK(change(&next));
    expect(GUEST_CAP_DOWNLOAD, "example.com", 60, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
    // The switch for saved sign-ins, turned off and on: such a page asks
    // again, the plain one does not.
    reset();
    CHECK(guest_policy_set_level(&policy, GUEST_CAP_WEB_PERSISTENT, GUEST_LEVEL_ALWAYS));
    guest_session_record_signed_in(&session, GUEST_CAP_WEB_REMOTE, "github.com", "", "", true, true, true,
            GUEST_ANSWER_SESSION, 0);
    next = policy;
    CHECK(guest_policy_set_level(&next, GUEST_CAP_WEB_PERSISTENT, GUEST_LEVEL_OFF));
    CHECK(change(&next));
    CHECK(guest_policy_set_level(&next, GUEST_CAP_WEB_PERSISTENT, GUEST_LEVEL_ALWAYS));
    CHECK(change(&next));
    CHECK(guest_policy_decide_signed_in(&policy, &session, GUEST_CAP_WEB_REMOTE, "github.com", "", "", true, 1)
            .verdict == GUEST_VERDICT_PROMPT);
    expect(GUEST_CAP_WEB_REMOTE, "github.com", 1, GUEST_VERDICT_ALLOW, GUEST_REASON_SESSION);
}

static enum guest_verdict page(enum guest_capability capability, bool saved_signins, double now) {
    return guest_policy_decide_signed_in(&policy, &session, capability, "github.com", "", "", saved_signins, now)
            .verdict;
}

static void answer_page(enum guest_capability capability, bool saved_signins, double now) {
    guest_session_record_signed_in(&session, capability, "github.com", "", "", saved_signins, true, true,
            GUEST_ANSWER_SESSION, now);
}

// A session grant covers a page with the saved sign-ins only when its question
// named them.
static void test_signed_in_grants(void) {
    const double idle = GUEST_SESSION_IDLE_SECONDS;
    const enum guest_capability pages[] = {GUEST_CAP_WEB_REMOTE, GUEST_CAP_PREVIEW_REMOTE};
    for (size_t i = 0; i < sizeof(pages) / sizeof(pages[0]); i++) {
        enum guest_capability cap = pages[i];
        reset();
        answer_page(cap, false, 0);
        CHECK(page(cap, false, 1) == GUEST_VERDICT_ALLOW);
        CHECK(page(cap, true, 1) == GUEST_VERDICT_PROMPT);
        // Asked for and given: both, and a later answer without them takes
        // nothing away while it lasts.
        answer_page(cap, true, 20);
        CHECK(page(cap, true, 21) == GUEST_VERDICT_ALLOW && page(cap, false, 21) == GUEST_VERDICT_ALLOW);
        answer_page(cap, false, 40);
        CHECK(page(cap, true, 41) == GUEST_VERDICT_ALLOW);
        // Once it has ended, a new one for the plain page is only that.
        answer_page(cap, false, 40 + idle);
        CHECK(page(cap, false, 41 + idle) == GUEST_VERDICT_ALLOW);
        CHECK(page(cap, true, 41 + idle) == GUEST_VERDICT_PROMPT);
        // Allow Once with them leaves nothing.
        reset();
        guest_session_record_signed_in(&session, cap, "github.com", "", "", true, true, true, GUEST_ANSWER_ONCE, 0);
        CHECK(page(cap, true, 1) == GUEST_VERDICT_PROMPT && page(cap, false, 1) == GUEST_VERDICT_PROMPT);
        // A lasting grant (self-test mode) asked nothing.
        reset();
        guest_session_add_grant(&session, cap, "github.com", 0, true);
        CHECK(page(cap, false, 1) == GUEST_VERDICT_ALLOW && page(cap, true, 1) == GUEST_VERDICT_PROMPT);
        // "Deny for now" refuses both, and ends a grant for both.
        reset();
        answer_page(cap, true, 0);
        guest_session_record_signed_in(&session, cap, "github.com", "", "", false, false, true, GUEST_ANSWER_HOLD, 1);
        CHECK(page(cap, true, 2) == GUEST_VERDICT_DENY && page(cap, false, 2) == GUEST_VERDICT_DENY);
        answer_page(cap, false, 1 + idle);
        CHECK(page(cap, true, 2 + idle) == GUEST_VERDICT_PROMPT);
    }
}

static void test_all(void);

int main(int argc, char **argv) {
    // One test alone ("policy-core admin-scope"), so that each check of a
    // fix can be run against the code before it.
    if (argc == 2 && strcmp(argv[1], "admin-scope") == 0) {
        test_admin_scope();
    test_confirm_only();
    test_always_allow();
    } else if (argc == 2 && strcmp(argv[1], "password-route") == 0) {
        test_password_route();
    } else {
        test_all();
    }
    printf("policy-core-ok %u checks\n", checks);
    return 0;
}

static void test_all(void) {
    test_table();
    test_defaults();
    test_session_grants();
    test_session_grant_end();
    test_signed_in_grants();
    test_changed_settings();
    test_deny_hold();
    test_lists();
    test_safe_mode();
    test_rates();
    test_cooldown_and_dialogs();
    test_auth();
    test_urls();
    test_escape();
    test_review_findings();
    test_navigation();
    test_admin_scope();
    test_confirm_only();
    test_always_allow();
    test_password_route();
}
