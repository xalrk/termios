// Tests for app/PageLimits.h. Run with tests/imports/run.sh.

#include <stdio.h>
#include "PageLimits.h"

static int failures;
#define CHECK(condition, what) do { if (!(condition)) { printf("FAIL %s\n", what); failures++; } } while (0)

int main(void) {
    struct page_messages calm = {0};
    bool allowed = true;
    for (int i = 0; i < 20 * PAGE_MESSAGE_RATE; i++)
        allowed = allowed && page_message_allowed(&calm, 100 + i / (double) (PAGE_MESSAGE_RATE / 2), 100);
    CHECK(allowed, "a page that logs steadily goes on");

    struct page_messages loop = {0};
    int taken = 0;
    for (int i = 0; i < 100000; i++)
        taken += page_message_allowed(&loop, 100, 10);
    CHECK(taken == PAGE_MESSAGE_RATE, "a page that logs in a loop is stopped at the limit");
    CHECK(!page_message_allowed(&loop, 500, 10), "and stays stopped");

    struct page_messages large = {0};
    CHECK(page_message_allowed(&large, 1, PAGE_MESSAGE_BYTES), "as much text as the limit");
    CHECK(!page_message_allowed(&large, 1.5, 1), "more text than the limit in one second");

    struct page_questions page = {0};
    CHECK(page_question_next(&page, 100, false) == PAGE_QUESTION_NO, "nothing is asked over another sheet");
    CHECK(page_question_next(&page, 100, true) == PAGE_QUESTION_ASK, "the first question");
    CHECK(page_question_next(&page, 100, true) == PAGE_QUESTION_NO, "a second one at the same time is not shown");
    page_question_answered(&page, 110, false);
    CHECK(page_question_next(&page, 130, true) == PAGE_QUESTION_ASK, "a later one is as the first");
    page_question_answered(&page, 131, false);
    CHECK(page_question_next(&page, 131.5, true) == PAGE_QUESTION_ASK_OR_STOP, "one right after can be the last");
    page_question_answered(&page, 132, true);
    CHECK(page_question_next(&page, 1000, true) == PAGE_QUESTION_NO, "after that none is shown");
    printf("page limits: %s\n", failures ? "FAILED" : "ok");
    return failures != 0;
}
