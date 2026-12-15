/* Host tests for main/adv_watch.c: an advertising set is started again when
 * it is wanted, nothing is connected on it and it went off (bench,
 * 2026-12-05/06: links that never came up left a set off for good).
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "adv_watch.h"
#include "test.h"

int failures, checks;

int main(void)
{
    adv_watch_t w = {0};
    int64_t t = 1000;

    /* On air and wanted: nothing to do. */
    for (int i = 0; i < 10; i++) {
        CHECK(!adv_watch_due(&w, true, true, t++));
    }
    /* It goes off with nothing connected (a link that never came up): a
     * connect event may still come, so wait the grace, then start it. */
    CHECK(!adv_watch_due(&w, true, false, t));
    CHECK(!adv_watch_due(&w, true, false, t + 1));
    CHECK(!adv_watch_due(&w, true, false, t + 2));
    CHECK(adv_watch_due(&w, true, false, t + 3));
    /* Started again: once, then it waits again if it still is not on. */
    CHECK(!adv_watch_due(&w, true, false, t + 4));
    CHECK(!adv_watch_due(&w, true, false, t + 6));
    CHECK(adv_watch_due(&w, true, false, t + 7));
    t += 20;

    /* A link that does come up: the device no longer wants the set (no room)
     * before the grace ends: nothing is started. */
    CHECK(!adv_watch_due(&w, true, false, t));
    CHECK(!adv_watch_due(&w, false, false, t + 1));
    for (int i = 2; i < 10; i++) {
        CHECK(!adv_watch_due(&w, false, false, t + i));
    }
    /* After that link: wanted again and off, and the clock starts afresh. */
    t += 20;
    CHECK(!adv_watch_due(&w, true, false, t));
    CHECK(!adv_watch_due(&w, true, false, t + 2));
    CHECK(adv_watch_due(&w, true, false, t + 3));
    /* Back on air in between: the clock starts over. */
    t += 20;
    CHECK(!adv_watch_due(&w, true, false, t));
    CHECK(!adv_watch_due(&w, true, true, t + 2));
    CHECK(!adv_watch_due(&w, true, false, t + 3));
    CHECK(!adv_watch_due(&w, true, false, t + 5));
    CHECK(adv_watch_due(&w, true, false, t + 6));
    /* Not wanted (signal loss, no CGM): never started. */
    adv_watch_t q = {0};
    for (int i = 0; i < 20; i++) {
        CHECK(!adv_watch_due(&q, false, false, t + i));
    }

    /* Bench, 2026-12-06: a pairing on the pump's link changed the
     * controller's address list, and NimBLE stopped every set (reason 29,
     * preempted). No link is coming: start again at once, not after the
     * grace; and if that start failed, the next check starts it. */
    adv_watch_t p = {0};
    CHECK(!adv_watch_due(&p, true, true, t));
    CHECK(adv_watch_ended(&p, 29));
    CHECK(adv_watch_due(&p, true, false, t + 1)); /* the same second: no grace */
    CHECK(adv_watch_due(&p, true, false, t + 1)); /* still off: again */
    CHECK(!adv_watch_due(&p, true, true, t + 2)); /* on air: done */
    CHECK(!adv_watch_due(&p, true, false, t + 3)); /* off again later: the grace is back */
    CHECK(!adv_watch_due(&p, true, false, t + 5));
    CHECK(adv_watch_due(&p, true, false, t + 6));
    /* A central's connection (reason 0): its connect event follows, so wait. */
    adv_watch_t c = {0};
    CHECK(!adv_watch_ended(&c, 0));
    CHECK(!adv_watch_due(&c, true, false, t));
    CHECK(!adv_watch_due(&c, false, false, t + 1)); /* it came up: no room, not wanted */
    /* Preempted but not wanted (signal loss): never started. */
    adv_watch_t n = {0};
    CHECK(adv_watch_ended(&n, 29));
    CHECK(!adv_watch_due(&n, false, false, t));

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
