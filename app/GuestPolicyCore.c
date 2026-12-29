// Decision logic for guest requests (see GuestPolicyCore.h).

#include <arpa/inet.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "GuestPolicyCore.h"

#define ALL_LEVELS (GUEST_LEVEL_BIT(GUEST_LEVEL_OFF) | GUEST_LEVEL_BIT(GUEST_LEVEL_ASK) | \
        GUEST_LEVEL_BIT(GUEST_LEVEL_SESSION) | GUEST_LEVEL_BIT(GUEST_LEVEL_ALWAYS))
#define OFF_ALWAYS (GUEST_LEVEL_BIT(GUEST_LEVEL_OFF) | GUEST_LEVEL_BIT(GUEST_LEVEL_ALWAYS))
#define OFF_ASK (GUEST_LEVEL_BIT(GUEST_LEVEL_OFF) | GUEST_LEVEL_BIT(GUEST_LEVEL_ASK))
#define OFF_SESSION (GUEST_LEVEL_BIT(GUEST_LEVEL_OFF) | GUEST_LEVEL_BIT(GUEST_LEVEL_SESSION))
#define OFF_SESSION_ALWAYS (OFF_SESSION | GUEST_LEVEL_BIT(GUEST_LEVEL_ALWAYS))
#define OFF_ASK_SESSION (OFF_ASK | GUEST_LEVEL_BIT(GUEST_LEVEL_SESSION))
#define OFF_ASK_ALWAYS (OFF_ASK | GUEST_LEVEL_BIT(GUEST_LEVEL_ALWAYS))

// The table from docs/GUEST_POLICY.md. Rates are tokens per second.
static const struct guest_capability_info capabilities[GUEST_CAP_COUNT] = {
    [GUEST_CAP_INFO] = {"info", "info", "Device information",
        "Programs read device and app facts such as battery and memory.",
        GUEST_LEVEL_ALWAYS, OFF_ALWAYS, .safe_mode = true},
    [GUEST_CAP_HAPTIC] = {"haptic", "haptic", "Haptics", "Programs play haptic patterns and vibrations of up to 5 seconds, up to 10 per second.",
        GUEST_LEVEL_ALWAYS, OFF_ALWAYS, .safe_mode = true, .rate = 10, .burst = 10},
    [GUEST_CAP_SAY] = {"say", "say", "Speech", "Programs speak text aloud and play audio files while Termios is in front.",
        GUEST_LEVEL_ALWAYS, OFF_ALWAYS},
    [GUEST_CAP_NOTIFY] = {"notify", "notify", "Notifications",
        "Programs post notifications marked as coming from Linux; 5 at once, 30 per hour.",
        GUEST_LEVEL_ALWAYS, OFF_ALWAYS, .rate = 30.0 / 3600.0, .burst = 5},
    [GUEST_CAP_DIALOG] = {"dialog", "dialog", "Dialogs",
        "Programs show alerts marked as coming from Linux, one at a time, up to 10 a minute.",
        GUEST_LEVEL_ALWAYS, OFF_ALWAYS, .rate = 10.0 / 60.0, .burst = 5},
    [GUEST_CAP_SHARE] = {"share", "share", "Share sheet", "Programs offer files or text in the system share sheet.",
        GUEST_LEVEL_ALWAYS, OFF_ALWAYS},
    [GUEST_CAP_OPEN_IN] = {"open-in", "open-in", "Open in another app",
        "Programs offer a file to another app through the system menu.",
        GUEST_LEVEL_ALWAYS, OFF_ALWAYS},
    [GUEST_CAP_OPEN_WEB] = {"open.web", "open", "Open web links",
        "Programs open http and https links; remembered hosts open without asking.",
        GUEST_LEVEL_SESSION, OFF_ASK_SESSION, GUEST_KEY_HOST, OFF_ALWAYS,
        .offer_session = true, .auth_always = true, .rate = 1.0 / 3.0, .burst = 1},
    [GUEST_CAP_OPEN_SCHEME] = {"open.scheme", "open", "Open other apps' links",
        "Programs open links of the URL schemes listed here, such as mailto.",
        GUEST_LEVEL_OFF, GUEST_LEVEL_BIT(GUEST_LEVEL_OFF), GUEST_KEY_SCHEME, OFF_ASK_ALWAYS,
        .list_only = true, .auth_always = true, .rate = 1.0 / 3.0, .burst = 1},
    [GUEST_CAP_SHORTCUT] = {"shortcut", "shortcut", "Run Shortcuts",
        "Programs run the user's Shortcuts; listed names can run without asking.",
        GUEST_LEVEL_ASK, OFF_ASK, GUEST_KEY_NAME, OFF_ASK_ALWAYS,
        .auth_always = true, .rate = 1.0 / 3.0, .burst = 2},
    [GUEST_CAP_CLIPBOARD_READ] = {"clipboard.read", "clipboard", "Read the clipboard",
        "Programs read /dev/clipboard. iOS may also ask before pasting.",
        GUEST_LEVEL_SESSION, ALL_LEVELS, .offer_session = true, .auth_always = true},
    [GUEST_CAP_CLIPBOARD_WRITE] = {"clipboard.write", "clipboard", "Write the clipboard",
        "Programs replace the clipboard through /dev/clipboard.",
        GUEST_LEVEL_ALWAYS, OFF_ALWAYS},
    [GUEST_CAP_LOCATION] = {"location", "location", "Location data",
        "Programs read the device position from /dev/location and termios location.",
        GUEST_LEVEL_OFF, OFF_SESSION_ALWAYS, .offer_session = true, .auth_always = true},
    [GUEST_CAP_KEEPALIVE] = {"keepalive", "keepalive", "Background keep-alive",
        "Programs keep Termios running in the background with location updates.",
        GUEST_LEVEL_SESSION, OFF_SESSION_ALWAYS, .offer_session = true, .auth_always = true},
    [GUEST_CAP_PREVIEW_LOOPBACK] = {"preview.local", "preview", "Preview local pages",
        "Programs show pages served on this device (127.0.0.1, localhost) in a sheet.",
        GUEST_LEVEL_ALWAYS, OFF_ALWAYS},
    [GUEST_CAP_PREVIEW_REMOTE] = {"preview.remote", "preview", "Preview remote pages",
        "Programs show pages from the network in a sheet; remembered hosts open without asking.",
        GUEST_LEVEL_SESSION, OFF_SESSION, GUEST_KEY_HOST, OFF_ALWAYS,
        .offer_session = true, .auth_always = true},
    [GUEST_CAP_INSTALL] = {"install.link", "install-ipa", "Install apps by link",
        "Programs hand an app package to an installer app; every install asks and needs authentication.",
        GUEST_LEVEL_ASK, OFF_ASK, .auth_every_use = true},
    [GUEST_CAP_AUTOMATION] = {"automation", "automation", "UI automation",
        "Programs drive other apps; each session asks and needs authentication.",
        GUEST_LEVEL_OFF, OFF_SESSION, .offer_session = true, .auth_every_use = true},
#define PROVISIONAL(cap, name, group, label, text, level, levels) [cap] = {name, group, label, text, level, levels, \
        .offer_session = ((levels) & GUEST_LEVEL_BIT(GUEST_LEVEL_SESSION)) != 0, \
        .auth_always = (level) != GUEST_LEVEL_ALWAYS}
    // Face ID is passive, so these ask every time: the tap on Allow is the
    // deliberate act.
    PROVISIONAL(GUEST_CAP_AUTH, "auth", "auth", "Authentication requests",
        "Programs ask the device owner to authenticate.", GUEST_LEVEL_ASK, OFF_ASK),
    PROVISIONAL(GUEST_CAP_SECRET, "secret", "secret", "Stored secrets",
        "Programs store and read secrets that Termios keeps for them.", GUEST_LEVEL_ASK, OFF_ASK),
    // The system picker, or the shutter the user presses, is the consent.
    PROVISIONAL(GUEST_CAP_PHOTOS, "photos", "pick", "Photos", "Programs receive photos or videos the user picks.",
        GUEST_LEVEL_ALWAYS, ALL_LEVELS),
    PROVISIONAL(GUEST_CAP_CAMERA, "camera", "camera", "Camera",
        "Programs show the camera; a picture is taken when the user presses the shutter.",
        GUEST_LEVEL_ALWAYS, ALL_LEVELS),
    PROVISIONAL(GUEST_CAP_CONTACTS, "contacts", "contacts", "Contacts", "Programs receive contacts the user picks.",
        GUEST_LEVEL_ALWAYS, ALL_LEVELS),
    PROVISIONAL(GUEST_CAP_SPEECH, "speech", "listen", "Speech recognition", "Programs turn speech into text.",
        GUEST_LEVEL_ASK, ALL_LEVELS),
    PROVISIONAL(GUEST_CAP_RECORD, "record", "record", "Recording", "Programs record from the microphone.",
        GUEST_LEVEL_ASK, ALL_LEVELS),
    [GUEST_CAP_DOWNLOAD] = {"download", "download", "Downloads",
        "Programs download URLs with iOS, also while Termios is suspended; remembered hosts download without asking.",
        GUEST_LEVEL_SESSION, OFF_ASK_SESSION, GUEST_KEY_HOST, OFF_ALWAYS,
        .offer_session = true, .auth_always = true},
    PROVISIONAL(GUEST_CAP_VISION, "vision", "vision", "Image recognition",
        "Programs recognise text and barcodes in their own image files, on the device.",
        GUEST_LEVEL_ALWAYS, OFF_ALWAYS),
    PROVISIONAL(GUEST_CAP_TORCH, "torch", "torch", "Torch", "Programs switch the torch on or off.",
        GUEST_LEVEL_ALWAYS, OFF_ALWAYS),
    PROVISIONAL(GUEST_CAP_BRIGHTNESS, "brightness", "brightness", "Screen brightness",
        "Programs read or set the screen brightness.", GUEST_LEVEL_ALWAYS, OFF_ALWAYS),
    PROVISIONAL(GUEST_CAP_AUDIO, "audio", "audio", "Audio route", "Programs read the output volume and audio route.",
        GUEST_LEVEL_ALWAYS, OFF_ALWAYS),
    PROVISIONAL(GUEST_CAP_SENSOR, "sensor", "sensor", "Motion sensors",
        "Programs read motion, attitude, pressure and proximity.", GUEST_LEVEL_SESSION, ALL_LEVELS),
    PROVISIONAL(GUEST_CAP_NETWORK, "network", "network", "Network information",
        "Programs read network interfaces and the current path.", GUEST_LEVEL_ALWAYS, OFF_ALWAYS),
    // The system picker or sheet is the consent for these.
    PROVISIONAL(GUEST_CAP_FILES_PICK, "files.pick", "files", "Copy in from Files",
        "Programs copy in files the user picks in the Files picker.", GUEST_LEVEL_ALWAYS, OFF_ALWAYS),
    PROVISIONAL(GUEST_CAP_FILES_MOUNT, "files.mount", "files", "Mount Files folders",
        "Programs mount a folder the user picks in the Files picker, and list or remove such mounts.",
        GUEST_LEVEL_ALWAYS, OFF_ALWAYS),
    PROVISIONAL(GUEST_CAP_FILES_EXPORT, "files.export", "export", "Save to Files",
        "Programs save copies of files to a place the user picks.", GUEST_LEVEL_ALWAYS, OFF_ALWAYS),
    PROVISIONAL(GUEST_CAP_QUICKLOOK, "quicklook", "quicklook", "Quick Look",
        "Programs show files in Quick Look.", GUEST_LEVEL_ALWAYS, OFF_ALWAYS),
    PROVISIONAL(GUEST_CAP_BUSY, "busy", "busy", "Busy jobs",
        "Programs mark work in progress so the keep-alive holds while it runs.", GUEST_LEVEL_ALWAYS, OFF_ALWAYS),
    PROVISIONAL(GUEST_CAP_NOTIFY_ASK, "notify.ask", "notify", "Notification questions",
        "Programs ask a question in a notification marked as coming from Linux; the answer goes back to them.",
        GUEST_LEVEL_ALWAYS, OFF_ALWAYS),
    // termios web open and goto, by destination host, on every navigation.
    [GUEST_CAP_WEB_LOCAL] = {"web.local", "web", "Web automation on this device",
        "Programs load pages served on this device (127.0.0.1, localhost) in a scriptable web view.",
        GUEST_LEVEL_ALWAYS, OFF_ALWAYS},
    [GUEST_CAP_WEB_REMOTE] = {"web.remote", "web", "Web automation of remote pages",
        "Programs load pages from the network in a scriptable web view; remembered hosts load without asking.",
        GUEST_LEVEL_SESSION, OFF_SESSION, GUEST_KEY_HOST, OFF_ALWAYS,
        .offer_session = true, .auth_always = true},
    // Guest programs can open listening sockets themselves; this covers the
    // command that does it for them.
    PROVISIONAL(GUEST_CAP_SERVE, "serve", "serve", "Serve files over HTTP",
        "Programs serve a guest directory over HTTP on this device, or with -a on the local network, which also "
        "needs Allow servers on the local network (net.listen).",
        GUEST_LEVEL_ALWAYS, OFF_ALWAYS),
#undef PROVISIONAL
    // A Shortcut or automation can run while nobody watches, so this is off
    // until the user turns it on, with authentication; never a prompt, since
    // most runs happen with Termios in the background.
    [GUEST_CAP_SHORTCUTS_RUN] = {"shortcuts.run", "shortcuts.run", "Allow Shortcuts to run commands",
        "The Run Command, Run Script File and Open Terminal with Command actions in Shortcuts and automations "
        "run Linux commands; each run is logged.",
        GUEST_LEVEL_OFF, OFF_ALWAYS, .auth_always = true},
    // Someone holding the locked phone can start a shortcut with Siri, and
    // whatever it passes on becomes a command; so a run needs the phone
    // unlocked unless the user allows this as well.
    [GUEST_CAP_SHORTCUTS_LOCKED] = {"shortcuts.locked", "shortcuts.locked",
        "Allow Shortcuts to run commands while the phone is locked",
        "Run Command, Run Script File and Queue Job also run while the phone is locked, for example from Siri or "
        "an automation; otherwise they first ask for the phone to be unlocked.",
        GUEST_LEVEL_OFF, OFF_ALWAYS, .auth_always = true},
    // The job runs later, when nobody watches, and only a template the guest
    // user defined; the action carries no command. Off until turned on, with
    // authentication, and never a prompt, as for shortcuts.run.
    [GUEST_CAP_SHORTCUTS_JOBS] = {"shortcuts.jobs", "shortcuts.jobs", "Allow Shortcuts to queue jobs",
        "The Queue Job action in Shortcuts and automations queues a job for termios jobd; it can only name a "
        "job template defined in Linux (termios job template add), never a command. Each job is logged.",
        GUEST_LEVEL_OFF, OFF_ALWAYS, .auth_always = true},
    // Refused by the kernel unless this is on (fs/net_policy.h); the app sets
    // the kernel's switch from it at launch and whenever the policy changes.
    [GUEST_CAP_DEVICE_SERVICES] = {"net.device-services", "net.device-services",
        "Allow connections to the phone's device services",
        "While a development VPN such as StosVPN or LocalDevVPN is on, Linux programs can connect to the phone's "
        "own developer services (lockdownd and the services it starts). A program that has the phone's pairing "
        "file could then do what a development tool on a computer can, such as installing apps or attaching a "
        "debugger.",
        GUEST_LEVEL_OFF, OFF_ALWAYS, .auth_always = true},
    // Guest TCP and UDP servers on the phone's network addresses: while off,
    // the kernel narrows wildcard binds to loopback and refuses binds to
    // other addresses (fs/net_policy.h); the app sets the kernel's switch
    // from it at launch and whenever the policy changes.
    [GUEST_CAP_NET_LISTEN] = {"net.listen", "net.listen", "Allow servers on the local network",
        "Linux programs accept connections from other devices: on the same Wi-Fi, on a VPN such as Tailscale, "
        "and on any other network the phone is on. While this is off, a server that listens on every address "
        "listens on this phone only (127.0.0.1), and listening on one of the phone's network addresses is "
        "refused. termios serve -a and termios sshd setup --listen wifi, vpn or all need it.",
        GUEST_LEVEL_OFF, OFF_ALWAYS, .auth_always = true},
    // The host bus SSH agent (docs/HOST_BUS.md). Off until the user turns
    // them on, with authentication; never session or always, since Face ID is
    // passive and the tap on Allow is the consent for each signature.
    [GUEST_CAP_SSH_SIGN] = {"ssh.sign", "ssh", "Sign in with SSH keys",
        "Programs ask to sign in to servers, or sign commits, with an SSH key kept in the Secure Enclave. "
        "Each signature asks here, then needs Face ID, Touch ID or the passcode, unless the key's own "
        "approval window is open. A program allowed to sign can log in to every server that trusts the key.",
        GUEST_LEVEL_OFF, OFF_ASK},
    [GUEST_CAP_SSH_KEY] = {"ssh.key", "ssh", "Manage SSH keys",
        "Programs create SSH keys in the Secure Enclave, change how often a key asks, or delete a key, "
        "which cannot be undone.",
        GUEST_LEVEL_OFF, OFF_ASK, .auth_every_use = true},
    // termios jit-exec runs code the program supplies in a hidden web view
    // with no network and no storage (docs/JIT_LANE.md); off until turned on.
    [GUEST_CAP_JIT] = {"jit", "jit", "Run tools in the JIT lane",
        "Programs run JavaScript and WebAssembly they supply, such as the TypeScript compiler, at full speed "
        "in a hidden web view with no network access, given only the files of the job.",
        GUEST_LEVEL_OFF, ALL_LEVELS, .offer_session = true, .auth_always = true},
    // termios midi: the instruments are outside the guest, so listing them,
    // sending to them and receiving from them asks, as recording does.
    [GUEST_CAP_MIDI] = {"midi", "midi", "MIDI instruments",
        "Programs list the MIDI instruments connected to the phone, send them messages and receive theirs.",
        GUEST_LEVEL_ASK, ALL_LEVELS, .offer_session = true, .auth_always = true},
    // The persistent web data store holds whatever the owner signed in to in
    // a persistent session or preview: scripts in such a page act as that
    // account. Off until turned on, with authentication; never a prompt of
    // its own, since the host prompt that follows names it.
    [GUEST_CAP_WEB_PERSISTENT] = {"web.persistent", "web", "Web automation with saved sign-ins",
        "termios web open --persistent and termios preview -p load pages with the cookies, storage and "
        "sign-ins Termios keeps between sessions, so a program's scripts run as whoever is signed in there.",
        GUEST_LEVEL_OFF, OFF_ALWAYS, .auth_always = true},
    // termios ble: which devices are near can tell where the phone is, so
    // this is off by default with the same levels as location.
    [GUEST_CAP_BLUETOOTH] = {"bluetooth", "bluetooth", "Bluetooth devices",
        "Programs see nearby Bluetooth devices, which can reveal where the phone is, and exchange data with them.",
        GUEST_LEVEL_OFF, OFF_SESSION_ALWAYS, .offer_session = true, .auth_always = true},
    // termios camera --capture takes a picture with no camera screen and no
    // shutter for the user to press, so unlike camera it is off by default,
    // with the levels of location; a banner names the program while the
    // camera is on. Three photos at once, then one every 5 seconds, so a
    // program that has it cannot film whoever looks at the phone.
    [GUEST_CAP_CAMERA_CAPTURE] = {"camera.capture", "camera", "Photos without the camera screen",
        "Programs take a photo while Termios is in front, without showing the camera or waiting for the shutter; "
        "a banner in the app names the program while the camera is on.",
        GUEST_LEVEL_OFF, OFF_SESSION_ALWAYS, .offer_session = true, .auth_always = true,
        .rate = 1.0 / 5.0, .burst = 3},
    // termios contacts --all reads every contact, where contacts gets only
    // those the user picks. Off by default, with the levels of location;
    // three reads at once, then one a minute.
    [GUEST_CAP_CONTACTS_LIST] = {"contacts.list", "contacts", "Read all contacts",
        "Programs read the name and phone numbers of every contact, without a picker.",
        GUEST_LEVEL_OFF, OFF_SESSION_ALWAYS, .offer_session = true, .auth_always = true,
        .rate = 1.0 / 60.0, .burst = 3},
    // sudo: every command as root asks and needs authentication. No
    // "always", and no "once per session": no tie to a tab or session keeps
    // out a program of the same user (one started in that tab is its program
    // in front, and any can write into the memory of the user's shells), so
    // each command is approved on its own. A stored "session" reads as
    // "ask" (guest_policy_set_level refuses it). Off sends sudo to the Linux
    // password (doas) instead. session_scoped stays as a second lock: a
    // grant would need a scope. The prompt has only Deny and Confirm, and a
    // refusal holds back nothing but that command (confirm_only).
    [GUEST_CAP_ADMIN] = {"admin", "sudo", "Administrator commands (sudo)",
        "sudo runs one command as root after Face ID, Touch ID or the passcode; off: sudo asks for the Linux "
        "password instead.",
        GUEST_LEVEL_ASK, OFF_ASK, .session_scoped = true, .auth_every_use = true, .confirm_only = true},
};

static const char *const level_ids[GUEST_LEVEL_COUNT] = {"off", "ask", "session", "always"};
static const char *const level_titles[GUEST_LEVEL_COUNT] = {
    "Off", "Ask every time", "Ask once per session", "Always"};

static const char *const hard_denied[] = {
    "shortcuts", "workflow", "livecontainer", "livecontainer2", "livecontainer3", "sidestore",
    "altstore", "itms-services", "itms-beta", "prefs", "app-prefs", "termios", "ictrl",
    "file", "javascript", "data", "blob", "about", "apple-magnifier", "esign", "scarlet", "feather", "ksign",
    "gbox", "altstore-classic", NULL,
};

static const char *const reason_texts[GUEST_REASON_COUNT] = {
    [GUEST_REASON_ALWAYS] = "allowed",
    [GUEST_REASON_SESSION] = "allowed for this session",
    [GUEST_REASON_ASK] = "asks every time",
    [GUEST_REASON_ASK_SESSION] = "asks once per session",
    [GUEST_REASON_OFF] = "turned off",
    [GUEST_REASON_NOT_LISTED] = "not on the allow-list",
    [GUEST_REASON_HARD_DENIED] = "never allowed",
    [GUEST_REASON_SAFE_MODE] = "safe mode is on",
    [GUEST_REASON_RATE_LIMITED] = "rate limit reached",
    [GUEST_REASON_PROMPT_LIMIT] = "too many permission prompts",
    [GUEST_REASON_COOLDOWN] = "denied moments ago",
    [GUEST_REASON_DIALOG_BUSY] = "another dialog is open",
    [GUEST_REASON_DIALOG_BACKOFF] = "too many dialogs were cancelled",
    [GUEST_REASON_INVALID] = "not a valid target",
    [GUEST_REASON_HELD] = "denied for now by the user",
};

static const char *const answer_texts[] = {
    [GUEST_ANSWER_DENY] = "denied by the user",
    [GUEST_ANSWER_ONCE] = "allowed once by the user",
    [GUEST_ANSWER_SESSION] = "allowed for this session by the user",
    [GUEST_ANSWER_TIMEOUT] = "no answer",
    [GUEST_ANSWER_UNAVAILABLE] = "Termios is not in the foreground",
    [GUEST_ANSWER_CANCELLED] = "the command was cancelled",
    [GUEST_ANSWER_AUTH_FAILED] = "authentication failed",
    [GUEST_ANSWER_HOLD] = "denied for now by the user",
    [GUEST_ANSWER_ALWAYS] = "always allowed by the user",
};

#define PROMPT_RATE (1.0 / 10.0)
#define PROMPT_BURST 3.0

const struct guest_capability_info *guest_capability_get(enum guest_capability capability) {
    if ((unsigned) capability >= GUEST_CAP_COUNT)
        return NULL;
    return &capabilities[capability];
}

int guest_capability_from_id(const char *id) {
    for (int i = 0; i < GUEST_CAP_COUNT; i++) {
        if (id != NULL && strcmp(id, capabilities[i].id) == 0)
            return i;
    }
    return -1;
}

const char *guest_level_id(enum guest_level level) {
    return (unsigned) level < GUEST_LEVEL_COUNT ? level_ids[level] : "off";
}

const char *guest_level_title(enum guest_level level) {
    return (unsigned) level < GUEST_LEVEL_COUNT ? level_titles[level] : level_titles[0];
}

int guest_level_from_id(const char *id) {
    for (int i = 0; i < GUEST_LEVEL_COUNT; i++) {
        if (id != NULL && strcmp(id, level_ids[i]) == 0)
            return i;
    }
    return -1;
}

const char *guest_reason_text(enum guest_reason reason) {
    return (unsigned) reason < GUEST_REASON_COUNT ? reason_texts[reason] : "denied";
}

const char *guest_answer_text(enum guest_answer answer) {
    return (unsigned) answer <= GUEST_ANSWER_ALWAYS ? answer_texts[answer] : "denied";
}

// --- Policy ---

void guest_policy_defaults(struct guest_policy *policy) {
    memset(policy, 0, sizeof(*policy));
    for (int i = 0; i < GUEST_CAP_COUNT; i++)
        policy->levels[i] = (uint8_t) capabilities[i].default_level;
}

int guest_policy_list_index(enum guest_capability capability) {
    switch (capability) {
        case GUEST_CAP_OPEN_WEB: return 0;
        case GUEST_CAP_OPEN_SCHEME: return 1;
        case GUEST_CAP_SHORTCUT: return 2;
        case GUEST_CAP_PREVIEW_REMOTE: return 3;
        case GUEST_CAP_WEB_REMOTE: return 4;
        case GUEST_CAP_DOWNLOAD: return 5;
        default: return -1;
    }
}

bool guest_policy_set_level(struct guest_policy *policy, enum guest_capability capability,
        enum guest_level level) {
    const struct guest_capability_info *info = guest_capability_get(capability);
    if (info == NULL || (unsigned) level >= GUEST_LEVEL_COUNT || !(info->levels & GUEST_LEVEL_BIT(level)))
        return false;
    policy->levels[capability] = (uint8_t) level;
    return true;
}

static size_t utf8_decode(const unsigned char *s, size_t available, uint32_t *code_point);
static bool hidden_code_point(uint32_t c);

// Names with controls, format characters or invalid bytes are refused,
// since a prompt could not show them as typed.
static bool valid_utf8_name(const char *text) {
    size_t length = strlen(text);
    if (length == 0 || length >= GUEST_POLICY_KEY_MAX)
        return false;
    for (size_t i = 0; i < length;) {
        uint32_t c;
        size_t step = utf8_decode((const unsigned char *) text + i, length - i, &c);
        if (step == 0 || hidden_code_point(c))
            return false;
        i += step;
    }
    return true;
}

static bool valid_scheme(const char *scheme) {
    if (!isalpha((unsigned char) scheme[0]))
        return false;
    size_t i = 0;
    for (; scheme[i] != '\0'; i++) {
        unsigned char c = (unsigned char) scheme[i];
        if (!(isalnum(c) || c == '+' || c == '-' || c == '.'))
            return false;
    }
    return i < GUEST_SCHEME_MAX;
}

bool guest_policy_canonical_key(enum guest_capability capability, const char *key, char *out, size_t size) {
    const struct guest_capability_info *info = guest_capability_get(capability);
    if (info == NULL || key == NULL || size == 0)
        return false;
    switch (info->key_kind) {
        case GUEST_KEY_NONE:
            out[0] = '\0';
            return key[0] == '\0';
        case GUEST_KEY_HOST: {
            bool idn;
            return guest_host_canonical(key, out, size, &idn);
        }
        case GUEST_KEY_SCHEME: {
            size_t length = strlen(key);
            if (length + 1 > size || !valid_scheme(key))
                return false;
            for (size_t i = 0; i <= length; i++)
                out[i] = (char) tolower((unsigned char) key[i]);
            return !guest_scheme_hard_denied(out) && !guest_scheme_is_web(out);
        }
        case GUEST_KEY_NAME:
            if (strlen(key) + 1 > size || !valid_utf8_name(key))
                return false;
            strcpy(out, key);
            return true;
    }
    return false;
}

static const struct guest_policy_list *policy_list(const struct guest_policy *policy,
        enum guest_capability capability) {
    int index = guest_policy_list_index(capability);
    return index < 0 ? NULL : &policy->lists[index];
}

int guest_policy_entry_level(const struct guest_policy *policy, enum guest_capability capability,
        const char *key) {
    const struct guest_policy_list *list = policy_list(policy, capability);
    if (list == NULL)
        return -1;
    for (unsigned i = 0; i < list->count; i++) {
        if (strcmp(list->entries[i].key, key) == 0)
            return list->entries[i].level;
    }
    return -1;
}

bool guest_policy_set_entry(struct guest_policy *policy, enum guest_capability capability,
        const char *key, enum guest_level level) {
    const struct guest_capability_info *info = guest_capability_get(capability);
    struct guest_policy_list *list = (struct guest_policy_list *) policy_list(policy, capability);
    char canonical[GUEST_POLICY_KEY_MAX];
    if (info == NULL || list == NULL || (unsigned) level >= GUEST_LEVEL_COUNT ||
            !(info->key_levels & GUEST_LEVEL_BIT(level)) ||
            !guest_policy_canonical_key(capability, key, canonical, sizeof(canonical)))
        return false;
    for (unsigned i = 0; i < list->count; i++) {
        if (strcmp(list->entries[i].key, canonical) == 0) {
            list->entries[i].level = (uint8_t) level;
            return true;
        }
    }
    if (list->count >= GUEST_POLICY_LIST_MAX)
        return false;
    strcpy(list->entries[list->count].key, canonical);
    list->entries[list->count].level = (uint8_t) level;
    list->count++;
    return true;
}

bool guest_policy_remove_entry(struct guest_policy *policy, enum guest_capability capability, const char *key) {
    struct guest_policy_list *list = (struct guest_policy_list *) policy_list(policy, capability);
    if (list == NULL)
        return false;
    for (unsigned i = 0; i < list->count; i++) {
        if (strcmp(list->entries[i].key, key) == 0) {
            memmove(&list->entries[i], &list->entries[i + 1], (list->count - i - 1) * sizeof(list->entries[0]));
            list->count--;
            return true;
        }
    }
    return false;
}

// What a list allows a target: its entry, or for targets not listed the
// capability's level (nothing for list-only capabilities).
static int listed_level(const struct guest_policy *policy, enum guest_capability capability, const char *key) {
    int entry = guest_policy_entry_level(policy, capability, key);
    if (entry >= 0)
        return entry;
    return capabilities[capability].list_only ? GUEST_LEVEL_OFF : policy->levels[capability];
}

bool guest_policy_change_needs_auth(const struct guest_policy *from, const struct guest_policy *to) {
    if (from->safe_mode && !to->safe_mode)
        return true;
    for (int i = 0; i < GUEST_CAP_COUNT; i++) {
        enum guest_capability capability = (enum guest_capability) i;
        // Any level raised, back from Off included.
        if (to->levels[i] > from->levels[i])
            return true;
        // Any entry that allows more than before, or a blocked one removed.
        const struct guest_policy_list *list = policy_list(to, capability);
        for (unsigned j = 0; list != NULL && j < list->count; j++) {
            if (list->entries[j].level > listed_level(from, capability, list->entries[j].key))
                return true;
        }
        list = policy_list(from, capability);
        for (unsigned j = 0; list != NULL && j < list->count; j++) {
            if (listed_level(to, capability, list->entries[j].key) > list->entries[j].level)
                return true;
        }
    }
    return false;
}

enum guest_always_change guest_policy_always_change(enum guest_capability capability, const char *key) {
    const struct guest_capability_info *info = guest_capability_get(capability);
    char canonical[GUEST_POLICY_KEY_MAX];
    if (info == NULL || key == NULL || info->confirm_only || info->auth_every_use || info->session_scoped)
        return GUEST_ALWAYS_NONE;
    if (info->key_kind != GUEST_KEY_NONE) {
        // Settings offers Always for one target at a time here.
        if (key[0] == '\0' || guest_policy_list_index(capability) < 0 ||
                !(info->key_levels & GUEST_LEVEL_BIT(GUEST_LEVEL_ALWAYS)) ||
                !guest_policy_canonical_key(capability, key, canonical, sizeof(canonical)) ||
                strcmp(canonical, key) != 0)
            return GUEST_ALWAYS_NONE;
        return GUEST_ALWAYS_ENTRY;
    }
    if (key[0] != '\0' || !(info->levels & GUEST_LEVEL_BIT(GUEST_LEVEL_ALWAYS)))
        return GUEST_ALWAYS_NONE;
    return GUEST_ALWAYS_LEVEL;
}

bool guest_policy_set_always(struct guest_policy *policy, enum guest_capability capability, const char *key) {
    if (policy->safe_mode)
        return false;
    switch (guest_policy_always_change(capability, key)) {
        case GUEST_ALWAYS_LEVEL:
            return guest_policy_set_level(policy, capability, GUEST_LEVEL_ALWAYS);
        case GUEST_ALWAYS_ENTRY:
            return guest_policy_set_entry(policy, capability, key, GUEST_LEVEL_ALWAYS);
        case GUEST_ALWAYS_NONE:
            break;
    }
    return false;
}

bool guest_policy_password_route(const struct guest_policy *policy) {
    return !policy->safe_mode && policy->levels[GUEST_CAP_ADMIN] == GUEST_LEVEL_OFF;
}

enum guest_level guest_policy_effective_level(const struct guest_policy *policy, enum guest_capability capability) {
    const struct guest_capability_info *info = guest_capability_get(capability);
    if (info == NULL || (policy->safe_mode && !info->safe_mode))
        return GUEST_LEVEL_OFF;
    if (!info->list_only)
        return (enum guest_level) policy->levels[capability];
    enum guest_level level = GUEST_LEVEL_OFF;
    const struct guest_policy_list *list = policy_list(policy, capability);
    for (unsigned i = 0; list != NULL && i < list->count; i++) {
        if (list->entries[i].level > level && !guest_scheme_hard_denied(list->entries[i].key))
            level = (enum guest_level) list->entries[i].level;
    }
    return level;
}

int guest_policy_group_level(const struct guest_policy *policy, const char *group) {
    int result = -1;
    bool found = false;
    for (int i = 0; i < GUEST_CAP_COUNT; i++) {
        if (group == NULL || strcmp(capabilities[i].group, group) != 0)
            continue;
        found = true;
        int level = guest_policy_effective_level(policy, (enum guest_capability) i);
        if (level != GUEST_LEVEL_OFF && (result < 0 || level < result))
            result = level;
    }
    if (!found)
        return -1;
    return result < 0 ? GUEST_LEVEL_OFF : result;
}

// --- Session ---

void guest_session_reset(struct guest_session *session) {
    memset(session, 0, sizeof(*session));
}

// The grant or hold for capability, key and scope. A hold is kept without a
// scope.
static struct guest_session_grant *grant_find_scoped(const struct guest_session *session,
        enum guest_capability capability, const char *key, const char *scope) {
    for (unsigned i = 0; i < session->grant_count; i++) {
        if (session->grants[i].capability == capability && strcmp(session->grants[i].key, key) == 0 &&
                strcmp(session->grants[i].scope, scope) == 0)
            return (struct guest_session_grant *) &session->grants[i];
    }
    return NULL;
}

static struct guest_session_grant *grant_find(const struct guest_session *session,
        enum guest_capability capability, const char *key) {
    return grant_find_scoped(session, capability, key, "");
}

static bool scope_usable(const struct guest_capability_info *info, const char *scope) {
    return info != NULL && (!info->session_scoped || scope[0] != '\0');
}

// The scope a grant is kept under: none for a capability that is not
// session_scoped.
static const char *grant_scope(const struct guest_capability_info *info, const char *scope) {
    return info != NULL && info->session_scoped ? scope : "";
}

static bool grant_live(const struct guest_session_grant *grant, double now) {
    return grant != NULL && (grant->lasting || now - grant->last_used < GUEST_SESSION_IDLE_SECONDS);
}

// A page with the saved sign-ins needs a grant whose question named them.
static bool grant_covers(const struct guest_session_grant *grant, bool saved_signins) {
    return !grant->hold && (grant->saved_signins || !saved_signins);
}

static bool has_grant_scoped(const struct guest_session *session, enum guest_capability capability,
        const char *key, const char *scope, bool saved_signins, double now) {
    const struct guest_capability_info *info = guest_capability_get(capability);
    const struct guest_session_grant *grant = scope_usable(info, scope) ?
            grant_find_scoped(session, capability, key, grant_scope(info, scope)) : NULL;
    if (grant_live(grant, now) && grant_covers(grant, saved_signins))
        return true;
    // A lasting grant (self-test mode) without a scope covers every scope.
    grant = grant_find(session, capability, key);
    return grant != NULL && grant->lasting && grant_covers(grant, saved_signins);
}

bool guest_session_has_grant(const struct guest_session *session, enum guest_capability capability,
        const char *key, double now) {
    return has_grant_scoped(session, capability, key, "", false, now);
}

void guest_session_grant_used(struct guest_session *session, enum guest_capability capability, const char *key,
        double now) {
    struct guest_session_grant *grant = grant_find(session, capability, key);
    if (grant_live(grant, now) && !grant->hold)
        grant->last_used = now;
}

bool guest_session_has_hold(const struct guest_session *session, enum guest_capability capability,
        const char *key, double now) {
    const struct guest_session_grant *grant = grant_find(session, capability, key);
    return grant_live(grant, now) && grant->hold;
}

bool guest_session_hold_refused(struct guest_session *session, enum guest_capability capability,
        const char *key, double now) {
    struct guest_session_grant *grant = grant_find(session, capability, key);
    if (!grant_live(grant, now) || !grant->hold)
        return false;
    grant->last_used = now;
    bool first = !grant->hold_logged;
    grant->hold_logged = true;
    return first;
}

static void grant_remove(struct guest_session *session, struct guest_session_grant *grant) {
    unsigned index = (unsigned) (grant - session->grants);
    session->grant_count--;
    memmove(grant, grant + 1, (session->grant_count - index) * sizeof(*grant));
    memset(&session->grants[session->grant_count], 0, sizeof(*grant));
    session->grant_next = 0;
}

static struct guest_session_grant *grant_slot(struct guest_session *session, enum guest_capability capability,
        const char *key, const char *scope) {
    struct guest_session_grant *grant = grant_find_scoped(session, capability, key, scope);
    if (grant == NULL && session->grant_count < GUEST_SESSION_GRANTS) {
        grant = &session->grants[session->grant_count++];
    } else if (grant == NULL) {
        grant = &session->grants[session->grant_next];
        session->grant_next = (session->grant_next + 1) % GUEST_SESSION_GRANTS;
        memset(grant, 0, sizeof(*grant));
    }
    grant->capability = (uint8_t) capability;
    strcpy(grant->key, key);
    strcpy(grant->scope, scope);
    return grant;
}

static void add_grant_scoped(struct guest_session *session, enum guest_capability capability, const char *key,
        const char *scope, bool saved_signins, double now, bool lasting) {
    if (strlen(key) >= GUEST_POLICY_KEY_MAX || strlen(scope) >= GUEST_SCOPE_MAX)
        return;
    struct guest_session_grant *grant = grant_slot(session, capability, key, scope);
    // What the grant in force already covers stays covered.
    grant->saved_signins = saved_signins || (grant_live(grant, now) && !grant->hold && grant->saved_signins);
    grant->lasting = (grant->lasting && !grant->hold) || lasting;
    grant->hold = grant->hold_logged = false;
    grant->last_used = now;
}

void guest_session_add_grant(struct guest_session *session, enum guest_capability capability, const char *key,
        double now, bool lasting) {
    add_grant_scoped(session, capability, key, "", false, now, lasting);
}

static void hold_add(struct guest_session *session, enum guest_capability capability, const char *key,
        double now) {
    if (strlen(key) >= GUEST_POLICY_KEY_MAX)
        return;
    struct guest_session_grant *grant = grant_slot(session, capability, key, "");
    grant->lasting = false;
    grant->hold = true;
    grant->saved_signins = false;
    grant->hold_logged = false;
    grant->last_used = now;
}

void guest_session_end_grants(struct guest_session *session) {
    unsigned kept = 0;
    for (unsigned i = 0; i < session->grant_count; i++) {
        if (session->grants[i].lasting)
            session->grants[kept++] = session->grants[i];
    }
    memset(&session->grants[kept], 0, (session->grant_count - kept) * sizeof(session->grants[0]));
    session->grant_count = kept;
    session->grant_next = 0;
}

// Whether every entry of one policy's list is the same in the other.
static bool entries_kept(const struct guest_policy *from, const struct guest_policy *to,
        enum guest_capability capability) {
    const struct guest_policy_list *list = policy_list(from, capability);
    for (unsigned i = 0; list != NULL && i < list->count; i++) {
        if (guest_policy_entry_level(to, capability, list->entries[i].key) != list->entries[i].level)
            return false;
    }
    return true;
}

bool guest_session_policy_changed(struct guest_session *session, const struct guest_policy *from,
        const struct guest_policy *to) {
    bool changed = false;
    for (int i = 0; i < GUEST_CAP_COUNT; i++) {
        enum guest_capability capability = (enum guest_capability) i;
        changed = changed || from->levels[i] != to->levels[i] || !entries_kept(from, to, capability) ||
                !entries_kept(to, from, capability);
    }
    bool signins = from->levels[GUEST_CAP_WEB_PERSISTENT] != to->levels[GUEST_CAP_WEB_PERSISTENT];
    for (unsigned i = session->grant_count; i-- > 0;) {
        struct guest_session_grant *grant = &session->grants[i];
        enum guest_capability capability = (enum guest_capability) grant->capability;
        if (signins)
            grant->saved_signins = false;
        if (!grant->lasting && (from->levels[capability] != to->levels[capability] ||
                guest_policy_entry_level(from, capability, grant->key) !=
                        guest_policy_entry_level(to, capability, grant->key)))
            grant_remove(session, grant);
    }
    return changed;
}

static double bucket_tokens(const struct guest_bucket *bucket, double rate, double burst, double now) {
    if (!bucket->started)
        return burst;
    double elapsed = now > bucket->updated ? now - bucket->updated : 0;
    double tokens = bucket->tokens + elapsed * rate;
    return tokens > burst ? burst : tokens;
}

static void bucket_take(struct guest_bucket *bucket, double rate, double burst, double now) {
    double tokens = bucket_tokens(bucket, rate, burst, now) - 1;
    bucket->tokens = tokens < -1 ? -1 : tokens;
    bucket->updated = now;
    bucket->started = true;
}

static bool cooling_down(const struct guest_session *session, enum guest_capability capability,
        const char *key, const char *requester, double now) {
    for (unsigned i = 0; i < GUEST_SESSION_COOLDOWNS; i++) {
        const struct guest_cooldown *cooldown = &session->cooldowns[i];
        if (cooldown->until > now && cooldown->capability == capability && strcmp(cooldown->key, key) == 0 &&
                strcmp(cooldown->requester, requester) == 0)
            return true;
    }
    return false;
}

static const struct guest_requester_bucket *requester_find(const struct guest_session *session, const char *id) {
    for (unsigned i = 0; i < GUEST_SESSION_REQUESTERS; i++) {
        if (session->requesters[i].id[0] != '\0' && strcmp(session->requesters[i].id, id) == 0)
            return &session->requesters[i];
    }
    return NULL;
}

// The prompt tokens left for a request, and the rate that refills the
// tighter bucket.
static double prompt_tokens_for(const struct guest_session *session, const char *requester, double now,
        double *rate) {
    if (requester[0] == '\0') {
        *rate = PROMPT_RATE;
        return bucket_tokens(&session->prompts, PROMPT_RATE, PROMPT_BURST, now);
    }
    const struct guest_requester_bucket *own = requester_find(session, requester);
    double mine = own != NULL ? bucket_tokens(&own->prompts, GUEST_REQUESTER_PROMPT_RATE,
            GUEST_REQUESTER_PROMPT_BURST, now) : GUEST_REQUESTER_PROMPT_BURST;
    double shared = bucket_tokens(&session->backstop, GUEST_BACKSTOP_PROMPT_RATE, GUEST_BACKSTOP_PROMPT_BURST, now);
    // The last shared token is kept for a requester that has not prompted
    // within GUEST_REQUESTER_RECENT_SECONDS.
    if (own != NULL && own->prompts.started && now - own->prompts.updated < GUEST_REQUESTER_RECENT_SECONDS)
        shared -= 1;
    if ((1 - mine) / GUEST_REQUESTER_PROMPT_RATE >= (1 - shared) / GUEST_BACKSTOP_PROMPT_RATE) {
        *rate = GUEST_REQUESTER_PROMPT_RATE;
        return mine;
    }
    *rate = GUEST_BACKSTOP_PROMPT_RATE;
    return shared;
}

static struct guest_decision verdict(enum guest_verdict result, enum guest_reason reason) {
    return (struct guest_decision) {.verdict = result, .reason = reason};
}

struct guest_decision guest_policy_decide(const struct guest_policy *policy, const struct guest_session *session,
        enum guest_capability capability, const char *key, double now) {
    return guest_policy_decide_for(policy, session, capability, key, "", now);
}

struct guest_decision guest_policy_decide_for(const struct guest_policy *policy, const struct guest_session *session,
        enum guest_capability capability, const char *key, const char *requester, double now) {
    return guest_policy_decide_scoped(policy, session, capability, key, requester, "", now);
}

struct guest_decision guest_policy_decide_scoped(const struct guest_policy *policy,
        const struct guest_session *session, enum guest_capability capability, const char *key, const char *requester,
        const char *scope, double now) {
    return guest_policy_decide_signed_in(policy, session, capability, key, requester, scope, false, now);
}

struct guest_decision guest_policy_decide_signed_in(const struct guest_policy *policy,
        const struct guest_session *session, enum guest_capability capability, const char *key, const char *requester,
        const char *scope, bool saved_signins, double now) {
    const struct guest_capability_info *info = guest_capability_get(capability);
    if (requester == NULL)
        requester = "";
    if (scope == NULL)
        scope = "";
    if (info == NULL || key == NULL || strlen(key) >= GUEST_POLICY_KEY_MAX || strlen(requester) >= GUEST_REQUESTER_MAX ||
            strlen(scope) >= GUEST_SCOPE_MAX)
        return verdict(GUEST_VERDICT_DENY, GUEST_REASON_INVALID);
    if ((info->key_kind == GUEST_KEY_NONE) != (key[0] == '\0'))
        return verdict(GUEST_VERDICT_DENY, GUEST_REASON_INVALID);
    if (info->key_kind == GUEST_KEY_SCHEME && (guest_scheme_hard_denied(key) || guest_scheme_is_web(key)))
        return verdict(GUEST_VERDICT_DENY, GUEST_REASON_HARD_DENIED);
    if (policy->safe_mode && !info->safe_mode)
        return verdict(GUEST_VERDICT_DENY, GUEST_REASON_SAFE_MODE);

    int entry = guest_policy_entry_level(policy, capability, key);
    if (saved_signins && entry == GUEST_LEVEL_ALWAYS)
        entry = GUEST_LEVEL_ASK;
    int level;
    if (info->list_only) {
        if (entry < 0)
            return verdict(GUEST_VERDICT_DENY, GUEST_REASON_NOT_LISTED);
        level = entry;
    } else {
        if (policy->levels[capability] == GUEST_LEVEL_OFF)
            return verdict(GUEST_VERDICT_DENY, GUEST_REASON_OFF);
        level = entry >= 0 ? entry : policy->levels[capability];
    }
    if (level == GUEST_LEVEL_OFF)
        return verdict(GUEST_VERDICT_DENY, GUEST_REASON_OFF);

    if (capability == GUEST_CAP_DIALOG) {
        if (session->dialogs_open > 0)
            return verdict(GUEST_VERDICT_DENY, GUEST_REASON_DIALOG_BUSY);
        if (now < session->dialog_blocked_until) {
            struct guest_decision backoff = verdict(GUEST_VERDICT_DENY, GUEST_REASON_DIALOG_BACKOFF);
            backoff.retry_after = session->dialog_blocked_until - now;
            return backoff;
        }
    }
    if (info->rate > 0) {
        double tokens = bucket_tokens(&session->buckets[capability], info->rate, info->burst, now);
        if (tokens < 1) {
            struct guest_decision limited = verdict(GUEST_VERDICT_DENY, GUEST_REASON_RATE_LIMITED);
            limited.retry_after = (1 - tokens) / info->rate;
            return limited;
        }
    }

    struct guest_decision decision = {.needs_auth = info->auth_every_use};
    if (level == GUEST_LEVEL_ALWAYS && !info->auth_every_use) {
        decision.verdict = GUEST_VERDICT_ALLOW;
        decision.reason = GUEST_REASON_ALWAYS;
        return decision;
    }
    if (level == GUEST_LEVEL_SESSION && has_grant_scoped(session, capability, key, scope, saved_signins, now)) {
        decision.verdict = GUEST_VERDICT_ALLOW;
        decision.reason = GUEST_REASON_SESSION;
        decision.needs_auth = false;
        return decision;
    }
    // A hold refuses every program, whatever its requester; never at ALWAYS.
    // A capability marked confirm_only never has a hold or a cooldown.
    if (!info->confirm_only && level != GUEST_LEVEL_ALWAYS && guest_session_has_hold(session, capability, key, now))
        return verdict(GUEST_VERDICT_DENY, GUEST_REASON_HELD);
    if (!info->confirm_only && cooling_down(session, capability, key, requester, now))
        return verdict(GUEST_VERDICT_DENY, GUEST_REASON_COOLDOWN);
    double prompt_rate;
    double prompt_tokens = prompt_tokens_for(session, requester, now, &prompt_rate);
    if (prompt_tokens < 1) {
        struct guest_decision limited = verdict(GUEST_VERDICT_DENY, GUEST_REASON_PROMPT_LIMIT);
        limited.retry_after = (1 - prompt_tokens) / prompt_rate;
        return limited;
    }
    decision.verdict = GUEST_VERDICT_PROMPT;
    decision.reason = level == GUEST_LEVEL_SESSION ? GUEST_REASON_ASK_SESSION : GUEST_REASON_ASK;
    // A session grant is only honoured at the session level, so only then
    // is it offered.
    decision.offer_session = info->offer_session && level == GUEST_LEVEL_SESSION && scope_usable(info, scope);
    decision.offer_hold = !info->confirm_only && level != GUEST_LEVEL_ALWAYS;
    decision.offer_always = !saved_signins && level != GUEST_LEVEL_ALWAYS &&
            guest_policy_always_change(capability, key) != GUEST_ALWAYS_NONE;
    return decision;
}

void guest_session_record(struct guest_session *session, enum guest_capability capability, const char *key,
        bool allowed, bool prompted, enum guest_answer answer, double now) {
    guest_session_record_for(session, capability, key, "", allowed, prompted, answer, now);
}

void guest_session_record_for(struct guest_session *session, enum guest_capability capability, const char *key,
        const char *requester, bool allowed, bool prompted, enum guest_answer answer, double now) {
    guest_session_record_scoped(session, capability, key, requester, "", allowed, prompted, answer, now);
}

void guest_session_record_scoped(struct guest_session *session, enum guest_capability capability, const char *key,
        const char *requester, const char *scope, bool allowed, bool prompted, enum guest_answer answer, double now) {
    guest_session_record_signed_in(session, capability, key, requester, scope, false, allowed, prompted, answer, now);
}

void guest_session_record_signed_in(struct guest_session *session, enum guest_capability capability, const char *key,
        const char *requester, const char *scope, bool saved_signins, bool allowed, bool prompted,
        enum guest_answer answer, double now) {
    const struct guest_capability_info *info = guest_capability_get(capability);
    if (requester == NULL)
        requester = "";
    if (scope == NULL)
        scope = "";
    if (info == NULL || key == NULL || strlen(requester) >= GUEST_REQUESTER_MAX || strlen(scope) >= GUEST_SCOPE_MAX)
        return;
    if (prompted && requester[0] == '\0') {
        bucket_take(&session->prompts, PROMPT_RATE, PROMPT_BURST, now);
    } else if (prompted) {
        struct guest_requester_bucket *own = (struct guest_requester_bucket *) requester_find(session, requester);
        if (own == NULL) {
            own = &session->requesters[session->requester_next];
            session->requester_next = (session->requester_next + 1) % GUEST_SESSION_REQUESTERS;
            memset(own, 0, sizeof(*own));
            strcpy(own->id, requester);
        }
        bucket_take(&own->prompts, GUEST_REQUESTER_PROMPT_RATE, GUEST_REQUESTER_PROMPT_BURST, now);
        bucket_take(&session->backstop, GUEST_BACKSTOP_PROMPT_RATE, GUEST_BACKSTOP_PROMPT_BURST, now);
    }
    if (allowed) {
        struct guest_session_grant *held = grant_find(session, capability, key);
        if (held != NULL && held->hold)
            grant_remove(session, held);
        if (info->rate > 0)
            bucket_take(&session->buckets[capability], info->rate, info->burst, now);
        if (prompted && answer == GUEST_ANSWER_SESSION && info->offer_session && scope_usable(info, scope)) {
            add_grant_scoped(session, capability, key, grant_scope(info, scope), saved_signins, now, false);
        } else if (!prompted) {
            struct guest_session_grant *grant = scope_usable(info, scope) ?
                    grant_find_scoped(session, capability, key, grant_scope(info, scope)) : NULL;
            if (grant_live(grant, now) && grant_covers(grant, saved_signins))
                grant->last_used = now;
        }
        return;
    }
    // confirm_only: a refusal refuses this request and nothing more.
    if (info->confirm_only)
        return;
    if (prompted && answer == GUEST_ANSWER_HOLD) {
        hold_add(session, capability, key, now);
        return;
    }
    if (prompted && (answer == GUEST_ANSWER_DENY || answer == GUEST_ANSWER_TIMEOUT ||
            answer == GUEST_ANSWER_AUTH_FAILED) && strlen(key) < GUEST_POLICY_KEY_MAX) {
        struct guest_cooldown *cooldown = &session->cooldowns[session->cooldown_next];
        session->cooldown_next = (session->cooldown_next + 1) % GUEST_SESSION_COOLDOWNS;
        cooldown->capability = (uint8_t) capability;
        strcpy(cooldown->key, key);
        strcpy(cooldown->requester, requester);
        cooldown->until = now + GUEST_PROMPT_COOLDOWN_SECONDS;
    }
}

void guest_session_dialog_begin(struct guest_session *session) {
    session->dialogs_open++;
}

void guest_session_dialog_end(struct guest_session *session, bool cancelled, double now) {
    if (session->dialogs_open > 0)
        session->dialogs_open--;
    if (!cancelled)
        return;
    session->dialog_cancels[session->dialog_cancel_next] = now;
    session->dialog_cancel_next = (session->dialog_cancel_next + 1) % GUEST_DIALOG_CANCELS;
    // The oldest of the last few cancels is the next slot to be overwritten.
    double oldest = session->dialog_cancels[session->dialog_cancel_next];
    if (oldest > 0 && now - oldest <= GUEST_DIALOG_CANCEL_WINDOW)
        session->dialog_blocked_until = now + GUEST_DIALOG_BACKOFF_SECONDS;
}

// --- Schemes ---

bool guest_scheme_hard_denied(const char *scheme) {
    for (int i = 0; hard_denied[i] != NULL; i++) {
        if (strcasecmp(scheme, hard_denied[i]) == 0)
            return true;
    }
    return false;
}

const char *const *guest_hard_denied_schemes(void) {
    return hard_denied;
}

bool guest_scheme_is_web(const char *scheme) {
    return strcasecmp(scheme, "http") == 0 || strcasecmp(scheme, "https") == 0;
}

enum guest_navigation guest_navigation_needs(const char *text, bool preview, enum guest_capability *capability,
        char *key, size_t key_size) {
    if (text == NULL || key == NULL || key_size == 0)
        return GUEST_NAVIGATION_REFUSE;
    struct guest_url *url = malloc(sizeof(*url));
    if (url == NULL)
        return GUEST_NAVIGATION_REFUSE;
    enum guest_navigation result = GUEST_NAVIGATION_REFUSE;
    if (guest_url_parse(text, url, NULL) && guest_scheme_is_web(url->scheme)) {
        bool local = url->host_class == GUEST_HOST_LOOPBACK;
        *capability = preview ? (local ? GUEST_CAP_PREVIEW_LOOPBACK : GUEST_CAP_PREVIEW_REMOTE) :
            (local ? GUEST_CAP_WEB_LOCAL : GUEST_CAP_WEB_REMOTE);
        const char *wanted = local ? "" : url->host;
        if (strlen(wanted) < key_size) {
            strcpy(key, wanted);
            result = GUEST_NAVIGATION_CHECK;
        }
    } else if (strncmp(text, "about:", 6) == 0) {
        result = GUEST_NAVIGATION_FREE;
    }
    free(url);
    return result;
}

// --- UTF-8 ---

// Decodes one code point; returns its length in bytes, or 0 for an invalid
// sequence (overlong, surrogate, beyond U+10FFFF, or truncated).
static size_t utf8_decode(const unsigned char *s, size_t available, uint32_t *code_point) {
    if (available == 0)
        return 0;
    unsigned char c = s[0];
    size_t length;
    uint32_t value, minimum;
    if (c < 0x80) {
        *code_point = c;
        return 1;
    } else if ((c & 0xe0) == 0xc0) {
        length = 2; value = c & 0x1f; minimum = 0x80;
    } else if ((c & 0xf0) == 0xe0) {
        length = 3; value = c & 0x0f; minimum = 0x800;
    } else if ((c & 0xf8) == 0xf0) {
        length = 4; value = c & 0x07; minimum = 0x10000;
    } else {
        return 0;
    }
    if (available < length)
        return 0;
    for (size_t i = 1; i < length; i++) {
        if ((s[i] & 0xc0) != 0x80)
            return 0;
        value = (value << 6) | (s[i] & 0x3f);
    }
    if (value < minimum || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
        return 0;
    *code_point = value;
    return length;
}

// Characters a prompt must not show as themselves: controls, line and
// paragraph separators, bidirectional controls, invisible and filler
// characters, and tag characters.
static bool hidden_code_point(uint32_t c) {
    return c < 0x20 || c == 0x7f || (c >= 0x80 && c <= 0x9f) || c == 0xad || c == 0x34f || c == 0x61c ||
            c == 0x115f || c == 0x1160 || c == 0x17b4 || c == 0x17b5 || (c >= 0x180b && c <= 0x180e) ||
            (c >= 0x200b && c <= 0x200f) || (c >= 0x2028 && c <= 0x202e) || (c >= 0x2060 && c <= 0x206f) ||
            c == 0x3164 || c == 0xfeff || c == 0xffa0 || (c >= 0xfff9 && c <= 0xfffb) ||
            (c >= 0x1d173 && c <= 0x1d17a) || (c >= 0xe0000 && c <= 0xe007f);
}

// Lowercases the letters people type in host names (fullwidth ASCII, Latin-1,
// Latin Extended-A, Greek, Cyrillic) so the same name gives the same
// punycode. 0 for a character with no simple lowercase (dotted capital I).
static uint32_t fold_host_case(uint32_t c) {
    if (c >= 0xff01 && c <= 0xff5e) // fullwidth ASCII
        c = c - 0xff01 + 0x21;
    if (c < 0x80)
        return (uint32_t) tolower((int) c);
    if ((c >= 0xc0 && c <= 0xde && c != 0xd7) || (c >= 0x391 && c <= 0x3a9 && c != 0x3a2) ||
            (c >= 0x410 && c <= 0x42f))
        return c + 0x20;
    if (c >= 0x400 && c <= 0x40f)
        return c + 0x50;
    if (c == 0x130)
        return 0;
    if (c == 0x178)
        return 0xff;
    if (((c >= 0x100 && c <= 0x137) || (c >= 0x14a && c <= 0x177)) && c % 2 == 0)
        return c + 1;
    if (((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17e)) && c % 2 == 1)
        return c + 1;
    switch (c) {
        case 0x386: return 0x3ac;
        case 0x388: case 0x389: case 0x38a: return c + 0x25;
        case 0x38c: return 0x3cc;
        case 0x38e: case 0x38f: return c + 0x3f;
    }
    return c;
}

// Characters that never belong in a host name.
static bool space_code_point(uint32_t c) {
    return c == 0xa0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200a) || c == 0x202f || c == 0x205f ||
            c == 0x3000 || c == 0xfffd;
}

// --- Display ---

struct text {
    char *data;
    size_t length, capacity;
    bool failed;
};

static void text_append(struct text *text, const char *data, size_t length) {
    if (text->failed)
        return;
    if (text->length + length + 1 > text->capacity) {
        size_t capacity = text->capacity ? text->capacity : 64;
        while (text->length + length + 1 > capacity)
            capacity *= 2;
        char *grown = realloc(text->data, capacity);
        if (grown == NULL) {
            text->failed = true;
            return;
        }
        text->data = grown;
        text->capacity = capacity;
    }
    memcpy(text->data + text->length, data, length);
    text->length += length;
    text->data[text->length] = '\0';
}

// Characters a unit shows: 1 for a character, the length of an escape.
static size_t unit_width(const char *unit, size_t length) {
    return unit[0] == '\\' ? length : 1;
}

char *guest_display_escape(const char *input, size_t max_chars) {
    const unsigned char *s = (const unsigned char *) (input != NULL ? input : "");
    size_t remaining = strlen((const char *) s);
    struct text out = {0};
    // Offsets of each displayed unit, so the middle can be cut on a boundary.
    size_t *units = malloc((remaining + 1) * sizeof(size_t));
    size_t unit_count = 0;
    if (units == NULL)
        return NULL;
    text_append(&out, "", 0);
    while (remaining > 0) {
        uint32_t c;
        size_t length = utf8_decode(s, remaining, &c);
        units[unit_count++] = out.length;
        char escaped[16];
        if (length == 0) {
            snprintf(escaped, sizeof(escaped), "\\x%02X", s[0]);
            text_append(&out, escaped, strlen(escaped));
            length = 1;
        } else if (c == '\\') {
            text_append(&out, "\\\\", 2);
        } else if (hidden_code_point(c) || space_code_point(c) || c == 0x2800) {
            snprintf(escaped, sizeof(escaped), "\\u{%04X}", c);
            text_append(&out, escaped, strlen(escaped));
        } else if (c == ' ' && unit_count >= 2 && out.length > 0 && out.data[out.length - 1] == ' ') {
            unit_count--; // runs of spaces show as one
        } else {
            text_append(&out, (const char *) s, length);
        }
        s += length;
        remaining -= length;
    }
    units[unit_count] = out.length;
    if (out.failed) {
        free(units);
        free(out.data);
        return NULL;
    }
    // Width counts what is shown: an escape is as wide as its text.
    size_t width = 0;
    for (size_t i = 0; i < unit_count; i++)
        width += unit_width(out.data + units[i], units[i + 1] - units[i]);
    if (max_chars >= 3 && width > max_chars) {
        size_t budget = (max_chars - 1) / 2, head = 0, used = 0;
        while (head < unit_count && used + unit_width(out.data + units[head], units[head + 1] - units[head]) <= budget) {
            used += unit_width(out.data + units[head], units[head + 1] - units[head]);
            head++;
        }
        budget = max_chars - 1 - used;
        size_t tail = unit_count;
        used = 0;
        while (tail > head && used + unit_width(out.data + units[tail - 1], units[tail] - units[tail - 1]) <= budget) {
            used += unit_width(out.data + units[tail - 1], units[tail] - units[tail - 1]);
            tail--;
        }
        struct text cut = {0};
        text_append(&cut, out.data, units[head]);
        text_append(&cut, "\xe2\x80\xa6", 3);
        text_append(&cut, out.data + units[tail], out.length - units[tail]);
        free(out.data);
        out = cut;
    }
    free(units);
    if (out.failed) {
        free(out.data);
        return NULL;
    }
    return out.data;
}

// --- Punycode (RFC 3492) ---

enum { PUNY_BASE = 36, PUNY_TMIN = 1, PUNY_TMAX = 26, PUNY_SKEW = 38, PUNY_DAMP = 700,
    PUNY_INITIAL_BIAS = 72, PUNY_INITIAL_N = 128 };

static uint32_t puny_adapt(uint32_t delta, uint32_t points, bool first) {
    delta = first ? delta / PUNY_DAMP : delta / 2;
    delta += delta / points;
    uint32_t k = 0;
    while (delta > ((PUNY_BASE - PUNY_TMIN) * PUNY_TMAX) / 2) {
        delta /= PUNY_BASE - PUNY_TMIN;
        k += PUNY_BASE;
    }
    return k + (PUNY_BASE - PUNY_TMIN + 1) * delta / (delta + PUNY_SKEW);
}

static char puny_digit(uint32_t d) {
    return (char) (d < 26 ? 'a' + d : '0' + d - 26);
}

// Encodes code points into out (without the "xn--" prefix); false on overflow.
static bool punycode_encode(const uint32_t *input, size_t count, char *out, size_t size) {
    size_t used = 0;
#define PUNY_PUT(ch) do { if (used + 1 >= size) return false; out[used++] = (ch); } while (0)
    size_t basic = 0;
    for (size_t i = 0; i < count; i++) {
        if (input[i] < 0x80) {
            PUNY_PUT((char) input[i]);
            basic++;
        }
    }
    if (basic > 0)
        PUNY_PUT('-');
    uint32_t n = PUNY_INITIAL_N, delta = 0, bias = PUNY_INITIAL_BIAS;
    size_t handled = basic;
    while (handled < count) {
        uint32_t m = UINT32_MAX;
        for (size_t i = 0; i < count; i++) {
            if (input[i] >= n && input[i] < m)
                m = input[i];
        }
        if ((uint64_t) (m - n) * (handled + 1) > UINT32_MAX - delta)
            return false;
        delta += (m - n) * (uint32_t) (handled + 1);
        n = m;
        for (size_t i = 0; i < count; i++) {
            if (input[i] < n && ++delta == 0)
                return false;
            if (input[i] != n)
                continue;
            uint32_t q = delta;
            for (uint32_t k = PUNY_BASE;; k += PUNY_BASE) {
                uint32_t t = k <= bias ? PUNY_TMIN : k >= bias + PUNY_TMAX ? PUNY_TMAX : k - bias;
                if (q < t)
                    break;
                PUNY_PUT(puny_digit(t + (q - t) % (PUNY_BASE - t)));
                q = (q - t) / (PUNY_BASE - t);
            }
            PUNY_PUT(puny_digit(q));
            bias = puny_adapt(delta, (uint32_t) handled + 1, handled == basic);
            delta = 0;
            handled++;
        }
        delta++;
        n++;
    }
#undef PUNY_PUT
    out[used] = '\0';
    return true;
}

// --- Hosts ---

static bool host_label_char(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
}

// WHATWG "ends in a number": the last label is decimal digits or 0x hex.
static bool ends_in_number(const char *host) {
    const char *last = strrchr(host, '.');
    last = last != NULL ? last + 1 : host;
    if (last[0] == '\0')
        return false;
    if (last[0] == '0' && (last[1] == 'x' || last[1] == 'X')) {
        for (const char *p = last + 2; *p != '\0'; p++) {
            if (!isxdigit((unsigned char) *p))
                return false;
        }
        return true;
    }
    for (const char *p = last; *p != '\0'; p++) {
        if (!isdigit((unsigned char) *p))
            return false;
    }
    return true;
}

static bool parse_ipv4_part(const char *part, size_t length, uint64_t *value) {
    if (length == 0)
        return false;
    int base = 10;
    if (length >= 2 && part[0] == '0' && (part[1] == 'x' || part[1] == 'X')) {
        base = 16;
        part += 2;
        length -= 2;
    } else if (length >= 2 && part[0] == '0') {
        base = 8;
        part++;
        length--;
    }
    uint64_t result = 0;
    for (size_t i = 0; i < length; i++) {
        int digit;
        char c = part[i];
        if (c >= '0' && c <= '9')
            digit = c - '0';
        else if (base == 16 && isxdigit((unsigned char) c))
            digit = tolower((unsigned char) c) - 'a' + 10;
        else
            return false;
        if (digit >= base)
            return false;
        result = result * (uint64_t) base + (uint64_t) digit;
        if (result > 0xffffffffULL)
            return false;
    }
    *value = result;
    return true;
}

// Numeric IPv4 forms (decimal, octal, hex, fewer than four parts) to a
// dotted quad, as browsers and inet_aton read them.
static bool parse_ipv4(const char *host, char *out, size_t size) {
    uint64_t parts[4];
    int count = 0;
    const char *p = host;
    for (;;) {
        const char *dot = strchr(p, '.');
        size_t length = dot != NULL ? (size_t) (dot - p) : strlen(p);
        if (count == 4 || !parse_ipv4_part(p, length, &parts[count]))
            return false;
        count++;
        if (dot == NULL)
            break;
        p = dot + 1;
    }
    uint64_t address = 0;
    for (int i = 0; i < count - 1; i++) {
        if (parts[i] > 255)
            return false;
        address |= parts[i] << (8 * (3 - i));
    }
    uint64_t last_limit = 1ULL << (8 * (5 - count));
    if (parts[count - 1] >= last_limit)
        return false;
    address |= parts[count - 1];
    int written = snprintf(out, size, "%u.%u.%u.%u", (unsigned) (address >> 24) & 255,
            (unsigned) (address >> 16) & 255, (unsigned) (address >> 8) & 255, (unsigned) address & 255);
    return written > 0 && (size_t) written < size;
}

static bool percent_decode(const char *in, size_t length, char *out, size_t size) {
    size_t used = 0;
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char) in[i];
        if (c == '%') {
            if (i + 2 >= length)
                return false;
            if (!isxdigit((unsigned char) in[i + 1]) || !isxdigit((unsigned char) in[i + 2]))
                return false;
            char hex[3] = {in[i + 1], in[i + 2], 0};
            c = (unsigned char) strtoul(hex, NULL, 16);
            i += 2;
        }
        if (c == 0 || used + 1 >= size)
            return false;
        out[used++] = (char) c;
    }
    out[used] = '\0';
    return true;
}

// Canonicalises one host name (no port, no brackets except for IPv6).
static bool canonical_host(const char *raw, size_t raw_length, char *out, size_t size, bool *idn) {
    *idn = false;
    if (raw_length == 0)
        return false;
    if (raw[0] == '[') {
        if (raw[raw_length - 1] != ']' || raw_length > 64)
            return false;
        char literal[64];
        memcpy(literal, raw + 1, raw_length - 2);
        literal[raw_length - 2] = '\0';
        unsigned char address[16];
        char text[INET6_ADDRSTRLEN];
        if (strchr(literal, '%') != NULL || inet_pton(AF_INET6, literal, address) != 1 ||
                inet_ntop(AF_INET6, address, text, sizeof(text)) == NULL)
            return false;
        int written = snprintf(out, size, "[%s]", text);
        return written > 0 && (size_t) written < size;
    }
    char decoded[GUEST_HOST_MAX * 4];
    if (!percent_decode(raw, raw_length, decoded, sizeof(decoded)))
        return false;
    // Ideographic and fullwidth full stops separate labels, as in IDNA.
    char dotted[sizeof(decoded)];
    size_t used = 0;
    for (const unsigned char *p = (const unsigned char *) decoded; *p != '\0';) {
        if ((p[0] == 0xe3 && p[1] == 0x80 && p[2] == 0x82) || (p[0] == 0xef && p[1] == 0xbc && p[2] == 0x8e) ||
                (p[0] == 0xef && p[1] == 0xbd && p[2] == 0xa1)) {
            dotted[used++] = '.';
            p += 3;
        } else {
            dotted[used++] = (char) *p++;
        }
    }
    dotted[used] = '\0';
    size_t length = strlen(dotted);
    if (length > 0 && dotted[length - 1] == '.')
        dotted[--length] = '\0';
    if (length == 0 || dotted[0] == '.')
        return false;

    char result[GUEST_HOST_MAX];
    size_t result_length = 0;
    const char *label = dotted;
    for (;;) {
        const char *end = strchr(label, '.');
        size_t label_length = end != NULL ? (size_t) (end - label) : strlen(label);
        if (label_length == 0)
            return false;
        uint32_t points[GUEST_HOST_MAX];
        size_t point_count = 0;
        bool ascii = true;
        for (size_t i = 0; i < label_length;) {
            uint32_t c;
            size_t step = utf8_decode((const unsigned char *) label + i, label_length - i, &c);
            // A label is at most 63 characters, so point_count stays below
            // the size of encoded[] below.
            if (step == 0 || point_count >= 63)
                return false;
            c = fold_host_case(c);
            if (c == 0 || (c >= 0x300 && c <= 0x36f) || (c >= 0xfe00 && c <= 0xfe0f) ||
                    (c >= 0xe0100 && c <= 0xe01ef))
                return false; // not mapped, or combining marks and variation selectors
            if (c < 0x80) {
                c = (uint32_t) tolower((int) c);
                if (!host_label_char((unsigned char) c))
                    return false;
            } else {
                if (hidden_code_point(c) || space_code_point(c))
                    return false;
                ascii = false;
            }
            points[point_count++] = c;
            i += step;
        }
        char encoded[GUEST_HOST_MAX];
        if (ascii) {
            for (size_t i = 0; i < point_count; i++)
                encoded[i] = (char) points[i];
            encoded[point_count] = '\0';
            if (strncmp(encoded, "xn--", 4) == 0)
                *idn = true;
        } else {
            strcpy(encoded, "xn--");
            if (!punycode_encode(points, point_count, encoded + 4, sizeof(encoded) - 4))
                return false;
            *idn = true;
        }
        size_t encoded_length = strlen(encoded);
        if (encoded_length > 63 || result_length + encoded_length + 2 > sizeof(result))
            return false;
        if (result_length > 0)
            result[result_length++] = '.';
        memcpy(result + result_length, encoded, encoded_length);
        result_length += encoded_length;
        result[result_length] = '\0';
        if (end == NULL)
            break;
        label = end + 1;
    }
    if (result_length > 253)
        return false;
    if (ends_in_number(result)) {
        char quad[16];
        if (!parse_ipv4(result, quad, sizeof(quad)))
            return false;
        strcpy(result, quad);
    }
    if (strlen(result) + 1 > size)
        return false;
    strcpy(out, result);
    return true;
}

bool guest_host_canonical(const char *host, char *out, size_t size, bool *idn) {
    bool unused;
    if (idn == NULL)
        idn = &unused;
    if (host == NULL)
        return false;
    size_t length = strlen(host);
    // A bare IPv6 address is accepted for allow-list entries.
    if (length > 0 && host[0] != '[' && strchr(host, ':') != NULL) {
        char bracketed[GUEST_HOST_MAX];
        if (length + 3 > sizeof(bracketed))
            return false;
        snprintf(bracketed, sizeof(bracketed), "[%s]", host);
        return canonical_host(bracketed, length + 2, out, size, idn);
    }
    return canonical_host(host, length, out, size, idn);
}

enum guest_host_class guest_host_classify(const char *host) {
    if (host == NULL || host[0] == '\0')
        return GUEST_HOST_NONE;
    if (host[0] == '[') {
        unsigned char a[16];
        char literal[INET6_ADDRSTRLEN];
        size_t length = strlen(host);
        if (length < 3 || length - 2 >= sizeof(literal))
            return GUEST_HOST_PUBLIC;
        memcpy(literal, host + 1, length - 2);
        literal[length - 2] = '\0';
        if (inet_pton(AF_INET6, literal, a) != 1)
            return GUEST_HOST_PUBLIC;
        static const unsigned char loopback[16] = {[15] = 1}, unspecified[16] = {0};
        static const unsigned char mapped[12] = {[10] = 0xff, [11] = 0xff};
        if (memcmp(a, loopback, 16) == 0 || memcmp(a, unspecified, 16) == 0)
            return GUEST_HOST_LOOPBACK;
        if (memcmp(a, mapped, 12) == 0) {
            char quad[16];
            snprintf(quad, sizeof(quad), "%u.%u.%u.%u", a[12], a[13], a[14], a[15]);
            return guest_host_classify(quad);
        }
        if ((a[0] & 0xfe) == 0xfc || (a[0] == 0xfe && (a[1] & 0xc0) == 0x80))
            return GUEST_HOST_PRIVATE;
        return GUEST_HOST_PUBLIC;
    }
    unsigned b[4];
    char tail;
    if (sscanf(host, "%u.%u.%u.%u%c", &b[0], &b[1], &b[2], &b[3], &tail) == 4 &&
            b[0] < 256 && b[1] < 256 && b[2] < 256 && b[3] < 256) {
        if (b[0] == 127 || b[0] == 0)
            return GUEST_HOST_LOOPBACK;
        if (b[0] == 10 || (b[0] == 172 && (b[1] & 0xf0) == 16) || (b[0] == 192 && b[1] == 168) ||
                (b[0] == 169 && b[1] == 254) || (b[0] == 100 && (b[1] & 0xc0) == 64))
            return GUEST_HOST_PRIVATE;
        return GUEST_HOST_PUBLIC;
    }
    size_t length = strlen(host);
    // Only the name itself: a subdomain of localhost may go to a DNS server.
    if (strcmp(host, "localhost") == 0)
        return GUEST_HOST_LOOPBACK;
    if (strchr(host, '.') == NULL || (length > 6 && strcmp(host + length - 6, ".local") == 0) ||
            (length > 7 && strcmp(host + length - 7, ".ts.net") == 0))
        return GUEST_HOST_PRIVATE;
    return GUEST_HOST_PUBLIC;
}

// --- URLs ---

static bool uri_kept(unsigned char c) {
    return isalnum(c) || strchr("-._~!$&'()*+,;=:@/?", c) != NULL;
}

static bool reg_name_char(unsigned char c) {
    return isalnum(c) || strchr("-._~!$&'()*+,;=%", c) != NULL;
}

static bool append(char *out, size_t size, size_t *used, const char *data, size_t length) {
    if (*used + length + 1 > size)
        return false;
    memcpy(out + *used, data, length);
    *used += length;
    out[*used] = '\0';
    return true;
}

// Copies the part after the authority, percent-encoding what RFC 3986 does
// not allow there. Controls are refused.
static bool append_rest(char *out, size_t size, size_t *used, const char *rest, const char **error) {
    bool fragment = false;
    for (const unsigned char *p = (const unsigned char *) rest; *p != '\0'; p++) {
        unsigned char c = *p;
        if (c < 0x20 || c == 0x7f) {
            *error = "control character in URL";
            return false;
        }
        char encoded[4];
        if (c == '%' && isxdigit(p[1]) && isxdigit(p[2])) {
            if (!append(out, size, used, (const char *) p, 3))
                goto long_url;
            p += 2;
            continue;
        }
        if (c == '#' && !fragment) {
            fragment = true;
        } else if (!uri_kept(c)) {
            snprintf(encoded, sizeof(encoded), "%%%02X", c);
            if (!append(out, size, used, encoded, 3))
                goto long_url;
            continue;
        }
        if (!append(out, size, used, (const char *) p, 1))
            goto long_url;
    }
    return true;
long_url:
    *error = "URL is too long";
    return false;
}

bool guest_url_parse(const char *text, struct guest_url *url, const char **error) {
    const char *unused;
    if (error == NULL)
        error = &unused;
    memset(url, 0, sizeof(*url));
    url->port = -1;
    if (text == NULL || strlen(text) >= GUEST_URL_MAX) {
        *error = "URL is too long";
        return false;
    }
    const char *colon = strchr(text, ':');
    size_t scheme_length = colon != NULL ? (size_t) (colon - text) : 0;
    if (scheme_length == 0 || scheme_length >= GUEST_SCHEME_MAX) {
        *error = "not a URL with a scheme";
        return false;
    }
    char scheme[GUEST_SCHEME_MAX];
    memcpy(scheme, text, scheme_length);
    scheme[scheme_length] = '\0';
    if (!valid_scheme(scheme)) {
        *error = "not a valid URL scheme";
        return false;
    }
    for (size_t i = 0; i < scheme_length; i++)
        scheme[i] = (char) tolower((unsigned char) scheme[i]);
    strcpy(url->scheme, scheme);
    bool web = guest_scheme_is_web(scheme);

    const char *rest = colon + 1;
    size_t used = 0;
    append(url->canonical, sizeof(url->canonical), &used, scheme, scheme_length);
    append(url->canonical, sizeof(url->canonical), &used, ":", 1);
    if (strncmp(rest, "//", 2) != 0) {
        if (web) {
            *error = "http and https URLs need //host";
            return false;
        }
        url->host_class = GUEST_HOST_NONE;
        return append_rest(url->canonical, sizeof(url->canonical), &used, rest, error);
    }
    const char *authority = rest + 2;
    size_t authority_length = strcspn(authority, "/?#");
    rest = authority + authority_length;
    for (size_t i = 0; i < authority_length; i++) {
        unsigned char c = (unsigned char) authority[i];
        if (c == '@') {
            *error = "user name or password in URL";
            return false;
        }
        if (c <= 0x20 || c == 0x7f || c == '\\') {
            *error = "space, control character or backslash in host";
            return false;
        }
    }
    // Split host and port; an IPv6 literal keeps its colons inside brackets.
    size_t host_length = authority_length;
    const char *port = NULL;
    if (authority[0] == '[') {
        const char *close = memchr(authority, ']', authority_length);
        if (close == NULL) {
            *error = "unterminated IPv6 address";
            return false;
        }
        host_length = (size_t) (close - authority) + 1;
        if (host_length < authority_length) {
            if (authority[host_length] != ':') {
                *error = "invalid host";
                return false;
            }
            port = authority + host_length + 1;
        }
    } else {
        const char *last = NULL;
        for (size_t i = 0; i < authority_length; i++) {
            if (authority[i] == ':')
                last = authority + i;
        }
        if (last != NULL) {
            host_length = (size_t) (last - authority);
            port = last + 1;
        }
    }
    if (port != NULL) {
        size_t port_length = (size_t) (authority + authority_length - port);
        long value = 0;
        for (size_t i = 0; i < port_length; i++) {
            if (!isdigit((unsigned char) port[i])) {
                *error = "invalid port";
                return false;
            }
            value = value * 10 + (port[i] - '0');
            if (value > 65535) {
                *error = "invalid port";
                return false;
            }
        }
        if (port_length > 0)
            url->port = (int) value;
    }
    if (web) {
        if (host_length == 0) {
            *error = "missing host";
            return false;
        }
        if (!canonical_host(authority, host_length, url->host, sizeof(url->host), &url->idn)) {
            *error = "invalid host name";
            return false;
        }
        if ((strcmp(scheme, "http") == 0 && url->port == 80) || (strcmp(scheme, "https") == 0 && url->port == 443))
            url->port = -1;
        url->host_class = guest_host_classify(url->host);
    } else {
        if (host_length >= sizeof(url->host)) {
            *error = "invalid host name";
            return false;
        }
        for (size_t i = 0; i < host_length; i++) {
            if (!reg_name_char((unsigned char) authority[i])) {
                *error = "invalid host name";
                return false;
            }
        }
        memcpy(url->host, authority, host_length);
        url->host[host_length] = '\0';
        url->host_class = GUEST_HOST_NONE;
    }
    append(url->canonical, sizeof(url->canonical), &used, "//", 2);
    if (!append(url->canonical, sizeof(url->canonical), &used, url->host, strlen(url->host)))
        goto long_url;
    if (url->port >= 0) {
        char port_text[16];
        snprintf(port_text, sizeof(port_text), ":%d", url->port);
        if (!append(url->canonical, sizeof(url->canonical), &used, port_text, strlen(port_text)))
            goto long_url;
    }
    return append_rest(url->canonical, sizeof(url->canonical), &used, rest, error);
long_url:
    *error = "URL is too long";
    return false;
}
