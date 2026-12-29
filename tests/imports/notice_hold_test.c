// Tests for app/NoticeHold.h. Run with tests/imports/run.sh.

#include <stdio.h>
#include "NoticeHold.h"

static int failures;
#define CHECK(condition, what) do { if (!(condition)) { printf("FAIL %s\n", what); failures++; } } while (0)

int main(void) {
    CHECK(notice_next(false, false, true, false) == NOTICE_WAIT, "nothing to show");
    CHECK(notice_next(true, false, true, false) == NOTICE_SHOW_BRIEFLY, "a success leaves by itself");
    CHECK(notice_next(true, true, true, false) == NOTICE_SHOW_KEPT, "a failure stays until it is tapped");
    CHECK(notice_next(true, false, false, false) == NOTICE_WAIT, "without an active window a success waits");
    CHECK(notice_next(true, true, false, false) == NOTICE_WAIT, "without an active window a failure waits");
    CHECK(notice_next(true, true, true, true) == NOTICE_WAIT, "a failure never takes the place of one not tapped yet");
    CHECK(notice_next(true, false, true, true) == NOTICE_SHOW_BRIEFLY, "a success is shown beside it");
    CHECK(notice_lines_listed(0) == 0 && notice_lines_listed(1) == 1, "few lines are all listed");
    CHECK(notice_lines_listed(NOTICE_LINES) == NOTICE_LINES, "as many as fit are all listed");
    CHECK(notice_lines_listed(NOTICE_LINES + 1) == NOTICE_LINES - 1, "above that the last line counts the others");
    printf("notice hold: %s\n", failures ? "FAILED" : "ok");
    return failures != 0;
}
