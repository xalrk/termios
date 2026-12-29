// Tests for app/GuestWebAccess.h. Build and run with tests/terminal/run.sh.

#include <stdio.h>
#include "GuestWebAccess.h"

static int failures;

#define CHECK(condition) do { if (!(condition)) { \
    printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); failures++; } } while (0)

int main(void) {
    int first, second, third;  // their addresses stand for navigations
    struct web_page page = {0};

    // Nothing loaded yet.
    CHECK(web_page_step(&page, page.document, true) == WEB_STEP_GO);

    // A page loads and is approved.
    web_page_started(&page, &first);
    CHECK(web_page_step(&page, page.document, true) == WEB_STEP_WAIT);
    web_page_committed(&page, &first);
    unsigned long approved = page.document;
    CHECK(web_page_step(&page, approved, true) == WEB_STEP_GO);

    // While another one loads slowly no action goes to the first page, and
    // when the load is given up the first page is still the approved one.
    web_page_started(&page, &second);
    CHECK(web_page_step(&page, approved, true) == WEB_STEP_WAIT);
    CHECK(web_page_step(&page, approved, false) == WEB_STEP_WAIT);
    web_page_stopped(&page, &second);
    CHECK(web_page_step(&page, approved, true) == WEB_STEP_GO);

    // The page changes while the question is open: asked again, also when the
    // new document has the same address.
    web_page_started(&page, &second);
    web_page_committed(&page, &second);
    CHECK(web_page_step(&page, approved, true) == WEB_STEP_ASK);

    // The end of a load that a newer one replaced does not end the wait.
    approved = page.document;
    web_page_started(&page, &first);
    web_page_started(&page, &third);
    web_page_stopped(&page, &first);
    CHECK(web_page_step(&page, approved, true) == WEB_STEP_WAIT);
    // Neither does its page, if it was shown first after all.
    web_page_committed(&page, &first);
    CHECK(web_page_step(&page, page.document, true) == WEB_STEP_WAIT);
    web_page_committed(&page, &third);
    CHECK(web_page_step(&page, page.document, true) == WEB_STEP_GO);
    CHECK(web_page_step(&page, approved, true) == WEB_STEP_ASK);

    // Navigations WebKit gives no object for.
    web_page_started(&page, NULL);
    CHECK(page.pending);
    web_page_committed(&page, &first);
    CHECK(!page.pending);
    web_page_started(&page, &first);
    web_page_stopped(&page, NULL);
    CHECK(!page.pending);

    // The page's process ends: only what works without a page goes on, once
    // it is asked for.
    approved = page.document;
    web_page_started(&page, &second);
    web_page_ended(&page);
    CHECK(web_page_step(&page, page.document, true) == WEB_STEP_ENDED);
    CHECK(web_page_step(&page, approved, false) == WEB_STEP_ASK);
    CHECK(web_page_step(&page, page.document, false) == WEB_STEP_GO);
    web_page_started(&page, &third);
    web_page_committed(&page, &third);
    CHECK(web_page_step(&page, page.document, true) == WEB_STEP_GO);

    CHECK(web_address_kind(NULL) == WEB_ADDRESS_EMPTY);
    CHECK(web_address_kind("") == WEB_ADDRESS_EMPTY);
    CHECK(web_address_kind("about:blank") == WEB_ADDRESS_EMPTY);
    CHECK(web_address_kind("about:blank#a") == WEB_ADDRESS_EMPTY);
    CHECK(web_address_kind("about:srcdoc") == WEB_ADDRESS_OTHER);
    CHECK(web_address_kind("https://example.com/") == WEB_ADDRESS_SITE);
    CHECK(web_address_kind("HTTP://127.0.0.1:8000/") == WEB_ADDRESS_SITE);
    CHECK(web_address_kind("data:text/html,x") == WEB_ADDRESS_OTHER);
    CHECK(web_address_kind("blob:https://example.com/1") == WEB_ADDRESS_OTHER);
    CHECK(web_address_kind("file:///x") == WEB_ADDRESS_OTHER);
    CHECK(web_address_kind("httpx://example.com/") == WEB_ADDRESS_OTHER);

    // Log messages: a page seen before keeps its document.
    page = (struct web_page) {.document = 5};
    CHECK(web_message_document(&page, 5, true) == 5);
    CHECK(web_message_document(&page, 4, true) == 4);
    CHECK(web_message_document(&page, 4, false) == 4);
    CHECK(web_message_document(&page, WEB_DOCUMENT_NONE, true) == 5);
    CHECK(web_message_document(&page, WEB_DOCUMENT_NONE, false) == WEB_DOCUMENT_NONE);

    // Cookies: the host's own, and those of a parent that it would send.
    CHECK(web_cookie_belongs("www.example.com", "www.example.com"));
    CHECK(web_cookie_belongs("www.example.com", ".www.example.com"));
    CHECK(web_cookie_belongs("WWW.example.com", ".Example.com"));
    CHECK(web_cookie_belongs("a.b.example.co.uk", ".example.co.uk"));
    CHECK(!web_cookie_belongs("www.example.com", "example.com"));  // for that host alone
    CHECK(!web_cookie_belongs("example.com", ".www.example.com"));
    CHECK(!web_cookie_belongs("example.com", "other.com"));
    CHECK(!web_cookie_belongs("badexample.com", ".example.com"));
    CHECK(!web_cookie_belongs("www.example.com", ".com"));
    CHECK(!web_cookie_belongs("www.example.co.uk", ".co.uk"));
    CHECK(!web_cookie_belongs("www.example.com.au", ".com.au"));
    CHECK(web_cookie_belongs("localhost", "localhost"));
    CHECK(web_cookie_belongs("127.0.0.1", "127.0.0.1"));
    CHECK(!web_cookie_belongs("127.0.0.1", ".0.0.1"));
    CHECK(web_cookie_belongs("::1", "::1"));
    CHECK(!web_cookie_belongs("127.0.0.1", "example.com"));
    CHECK(!web_cookie_belongs("", "example.com"));
    CHECK(!web_cookie_belongs("example.com", ""));
    CHECK(!web_cookie_belongs("example.com", "."));

    // confirm()
    struct web_questions questions = {0};
    CHECK(web_confirm_decide(&questions, false, false) == WEB_CONFIRM_YES);
    CHECK(web_confirm_decide(&questions, true, true) == WEB_CONFIRM_ASK);
    CHECK(web_confirm_decide(&questions, true, false) == WEB_CONFIRM_NO);
    unsigned long serial = web_question_open(&questions);
    CHECK(web_confirm_decide(&questions, true, true) == WEB_CONFIRM_NO);
    // The tap and the closing sheet both answer; one of them counts.
    CHECK(web_question_answer(&questions, serial));
    CHECK(!web_question_answer(&questions, serial));
    CHECK(web_confirm_decide(&questions, true, true) == WEB_CONFIRM_ASK_OR_STOP);
    unsigned long next = web_question_open(&questions);
    CHECK(!web_question_answer(&questions, serial));
    CHECK(questions.open);
    CHECK(web_question_answer(&questions, next));
    questions.stopped = true;
    CHECK(web_confirm_decide(&questions, true, true) == WEB_CONFIRM_NO);
    // The session goes back behind the terminal.
    CHECK(web_confirm_decide(&questions, false, false) == WEB_CONFIRM_YES);

    if (failures == 0)
        printf("web access: ok\n");
    return failures != 0;
}
