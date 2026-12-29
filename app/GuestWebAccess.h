//
//  GuestWebAccess.h
//
//  Which document of a termios web session an answer of the user is for, what
//  belongs to that document, and who answers a page's confirm(). Plain C so it
//  can be tested off device (tests/terminal).
//

#ifndef GUEST_WEB_ACCESS_H
#define GUEST_WEB_ACCESS_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>
#include <strings.h>

// --- The document that is shown ---

// WebKit reports the address of a page that is still loading while the page
// before it is shown and takes every action. So documents are counted as
// they replace each other, and an answer counts for one document.
struct web_page {
    unsigned long document;   // goes up with each document; 0 before the first
    bool pending;             // another document was asked for and is not shown yet
    const void *navigation;   // the navigation it comes from, NULL when unknown
    bool ended;               // the page's process or its session ended
};

// A load was asked for, or WebKit began one.
static inline void web_page_started(struct web_page *page, const void *navigation) {
    page->pending = true;
    page->navigation = navigation;
}

// The load failed or was cancelled. The end of an older one, which a newer
// one replaced, changes nothing.
static inline void web_page_stopped(struct web_page *page, const void *navigation) {
    if (navigation == NULL || page->navigation == NULL || navigation == page->navigation) {
        page->pending = false;
        page->navigation = NULL;
    }
}

// The document of navigation is shown now.
static inline void web_page_committed(struct web_page *page, const void *navigation) {
    page->document++;
    page->ended = false;
    web_page_stopped(page, navigation);
}

static inline void web_page_ended(struct web_page *page) {
    page->document++;
    page->ended = true;
    page->pending = false;
    page->navigation = NULL;
}

enum web_step {
    WEB_STEP_GO,    // the action is for the document that was approved
    WEB_STEP_WAIT,  // another document is on its way
    WEB_STEP_ASK,   // the document was not approved
    WEB_STEP_ENDED, // no page is left to act on
};

// Right before an action: approved is the document the permission was asked
// for. runs_in_page is false for what works without a living page, such as
// reload.
static inline enum web_step web_page_step(const struct web_page *page, unsigned long approved, bool runs_in_page) {
    if (page->pending)
        return WEB_STEP_WAIT;
    if (page->ended && runs_in_page)
        return WEB_STEP_ENDED;
    return page->document == approved ? WEB_STEP_GO : WEB_STEP_ASK;
}

enum web_address {
    WEB_ADDRESS_EMPTY, // nothing loaded or about:blank: no site's content
    WEB_ADDRESS_SITE,  // http or https: the permission for its host decides
    WEB_ADDRESS_OTHER, // data:, blob: and the rest: may hold a site's content without naming it
};

static inline enum web_address web_address_kind(const char *address) {
    if (address == NULL || address[0] == '\0' || strcasecmp(address, "about:blank") == 0 ||
            strncasecmp(address, "about:blank#", 12) == 0)
        return WEB_ADDRESS_EMPTY;
    if (strncasecmp(address, "http://", 7) == 0 || strncasecmp(address, "https://", 8) == 0)
        return WEB_ADDRESS_SITE;
    return WEB_ADDRESS_OTHER;
}

// --- What belongs to the shown page ---

// The document of an entry whose own is not known; never given to anyone.
#define WEB_DOCUMENT_NONE (~0UL)

// The document a log message is from. known is the one its page was seen
// with before, WEB_DOCUMENT_NONE for a page not seen yet: that is the shown
// one if it has the same host, and otherwise one that is already gone.
static inline unsigned long web_message_document(const struct web_page *page, unsigned long known, bool same_host) {
    if (known != WEB_DOCUMENT_NONE)
        return known;
    return same_host ? page->document : WEB_DOCUMENT_NONE;
}

static inline bool web_host_is_address(const char *host) {
    const char *last = strrchr(host, '.');
    last = last != NULL ? last + 1 : host;
    return strchr(host, ':') != NULL || (last[0] != '\0' && strspn(last, "0123456789") == strlen(last));
}

// Whether registrations are made directly under the domain. WebKit refuses
// cookies for the whole public suffix list; this knows its common shapes,
// "com" and "co.uk", so that a store with such a cookie gives none away.
static inline bool web_public_suffix(const char *domain) {
    const char *dot = strchr(domain, '.');
    if (dot == NULL)
        return true;
    if (strlen(dot + 1) != 2)
        return false;
    static const char *const second[] = {"ac", "co", "com", "edu", "go", "gob", "gov", "ltd", "me", "mil", "ne",
            "net", "nom", "or", "org", "plc", "sch"};
    size_t length = (size_t) (dot - domain);
    for (size_t i = 0; i < sizeof(second) / sizeof(second[0]); i++) {
        if (strlen(second[i]) == length && strncasecmp(second[i], domain, length) == 0)
            return true;
    }
    return false;
}

// Whether a cookie goes to host (RFC 6265, 5.1.3 and 5.3). domain is the
// cookie's: with a leading dot it holds for the hosts below it too, without
// one only for the host that set it.
static inline bool web_cookie_belongs(const char *host, const char *domain) {
    bool below = domain[0] == '.';
    if (below)
        domain++;
    size_t length = strlen(domain), whole = strlen(host);
    if (length == 0 || whole == 0)
        return false;
    if (strcasecmp(host, domain) == 0)
        return true;
    return below && whole > length + 1 && host[whole - length - 1] == '.' &&
            strcasecmp(host + whole - length, domain) == 0 && !web_host_is_address(host) &&
            !web_public_suffix(domain);
}

// --- alert(), confirm(), and prompt() ---

enum web_dialog {
    WEB_DIALOG_ALERT,
    WEB_DIALOG_CONFIRM,
    WEB_DIALOG_PROMPT,
};

// The dialogs of one shown session, all kinds together.
struct web_questions {
    unsigned long serial;
    unsigned asked;
    bool open;
    bool stopped;  // the user asked for no more of them
};

enum web_confirm {
    WEB_CONFIRM_YES,
    WEB_CONFIRM_NO,
    WEB_CONFIRM_ASK,
    WEB_CONFIRM_ASK_OR_STOP, // with a button that stops further questions
};

// A page behind the terminal is driven by a program and gets yes. In a shown
// one only the user says yes: what cannot be asked now (visible is false when
// something covers the sheet) is answered no, and so is a second question
// while one is open. No is false for confirm() and null for prompt().
static inline enum web_confirm web_confirm_decide(const struct web_questions *questions, bool shown, bool visible) {
    if (!shown)
        return WEB_CONFIRM_YES;
    if (questions->open || questions->stopped || !visible)
        return WEB_CONFIRM_NO;
    return questions->asked > 0 ? WEB_CONFIRM_ASK_OR_STOP : WEB_CONFIRM_ASK;
}

static inline unsigned long web_question_open(struct web_questions *questions) {
    questions->open = true;
    questions->asked++;
    return ++questions->serial;
}

// True for the first answer to a question only: WebKit wants exactly one.
static inline bool web_question_answer(struct web_questions *questions, unsigned long serial) {
    if (!questions->open || questions->serial != serial)
        return false;
    questions->open = false;
    return true;
}

#endif
