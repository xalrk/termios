//
//  PageLimits.h
//
//  What a page in termios preview may ask of the app: how many messages it
//  may send before it is no longer listened to, and when its confirm() is
//  shown to the user. Plain C, so it can be tested without a device
//  (tests/imports/page_limits_test.c).
//

#ifndef PAGE_LIMITS_H
#define PAGE_LIMITS_H

#include <stdbool.h>
#include <stddef.h>

// The limits of termios web (GuestWeb.m): more than this in one second ends
// the page's logging, so that it cannot keep the main thread busy.
#define PAGE_MESSAGE_RATE 500
#define PAGE_MESSAGE_BYTES ((size_t) 2 << 20)

struct page_messages {
    double window_start; // seconds
    unsigned messages;
    size_t bytes;
    bool stopped;
};

// Counts one message. False when it is above the limit; from then on every
// message is.
static inline bool page_message_allowed(struct page_messages *page, double now, size_t bytes) {
    if (page->stopped)
        return false;
    if (now - page->window_start >= 1 || now < page->window_start) {
        page->window_start = now;
        page->messages = 0;
        page->bytes = 0;
    }
    page->messages++;
    page->bytes += bytes;
    page->stopped = page->messages > PAGE_MESSAGE_RATE || page->bytes > PAGE_MESSAGE_BYTES;
    return !page->stopped;
}

// A question this soon after the last answer comes with a way to end them:
// a page that asks in a loop would otherwise keep the user from Close.
#define PAGE_QUESTION_AGAIN_SECONDS 10

// An answer given without showing the question comes this much later, so that
// a page that asks in a loop does not keep the main thread busy.
#define PAGE_QUESTION_UNSEEN_DELAY 0.25
// OK works only after this long, as the buttons of the app's own permission
// question: a tap meant for what was there before answers nothing.
#define PAGE_QUESTION_OK_DELAY 0.6

struct page_questions {
    bool showing;
    bool stopped;   // by the user, or because the sheet closed
    bool answered;  // at least once
    double last_answer;
};

enum page_question {
    PAGE_QUESTION_NO,           // answered no without being shown
    PAGE_QUESTION_ASK,
    PAGE_QUESTION_ASK_OR_STOP,  // shown with a button that ends the questions
};

// can_show: the sheet is in front with nothing over it. One question at a
// time: one that comes while another is shown is not kept for later.
static inline enum page_question page_question_next(struct page_questions *page, double now, bool can_show) {
    if (page->showing || page->stopped || !can_show)
        return PAGE_QUESTION_NO;
    page->showing = true;
    return page->answered && now - page->last_answer < PAGE_QUESTION_AGAIN_SECONDS ? PAGE_QUESTION_ASK_OR_STOP :
            PAGE_QUESTION_ASK;
}

static inline void page_question_answered(struct page_questions *page, double now, bool stop) {
    page->showing = false;
    page->answered = true;
    page->last_answer = now;
    page->stopped = page->stopped || stop;
}

#endif
