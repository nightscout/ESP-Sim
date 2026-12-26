/* Host tests for main/wifi_fallback.c: a board whose saved network cannot be
 * joined goes back to its own access point, and finds the network again.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include "wifi_fallback.h"
#include "test.h"

int failures, checks;

#define LIMIT 60

/* Ticks every second in (from, to], wanting nothing to happen. */
static void quiet(wifi_fallback_t *w, int phones, int64_t from, int64_t to)
{
    for (int64_t t = from + 1; t <= to; t++) {
        CHECK(wifi_fallback_tick(w, phones, t) == WIFI_DO_NOTHING);
    }
}

/* A board that has just gone to its access point, at LIMIT. */
static wifi_fallback_t on_own_ap(void)
{
    wifi_fallback_t w;
    wifi_fallback_start(&w, LIMIT, 0);
    CHECK(wifi_fallback_tick(&w, 0, LIMIT) == WIFI_DO_START_AP);
    CHECK(w.phase == WIFI_OWN_AP);
    return w;
}

static void test_joins(void)
{
    wifi_fallback_t w;
    wifi_fallback_start(&w, LIMIT, 100);
    quiet(&w, 0, 100, 104);
    CHECK(wifi_fallback_disconnected(&w, 104) == WIFI_DO_CONNECT);
    CHECK(wifi_fallback_got_ip(&w) == WIFI_DO_NOTHING);
    CHECK(w.phase == WIFI_JOINED);
    quiet(&w, 0, 104, 10000);
    CHECK(wifi_fallback_got_ip(&w) == WIFI_DO_NOTHING); /* a changed address */
    CHECK(w.phase == WIFI_JOINED);
}

/* The network is not there, or the password is wrong: every try fails. */
static void test_network_missing(void)
{
    wifi_fallback_t w;
    wifi_fallback_start(&w, LIMIT, 0);
    for (int64_t t = 1; t < LIMIT; t++) {
        if (t % 3 == 0) {
            CHECK(wifi_fallback_disconnected(&w, t) == WIFI_DO_CONNECT);
        }
        CHECK(wifi_fallback_tick(&w, 0, t) == WIFI_DO_NOTHING);
    }
    CHECK(wifi_fallback_tick(&w, 0, LIMIT) == WIFI_DO_START_AP);
    /* The station stops: its last events must not start it again. */
    CHECK(wifi_fallback_disconnected(&w, LIMIT) == WIFI_DO_NOTHING);
    CHECK(wifi_fallback_got_ip(&w) == WIFI_DO_NOTHING);
    CHECK(w.phase == WIFI_OWN_AP);
}

/* The network takes the board but gives no address: no event ever comes. */
static void test_no_address(void)
{
    wifi_fallback_t w;
    wifi_fallback_start(&w, LIMIT, 0);
    quiet(&w, 0, 0, LIMIT - 1);
    CHECK(wifi_fallback_tick(&w, 0, LIMIT) == WIFI_DO_START_AP);
}

static void test_network_lost_later(void)
{
    wifi_fallback_t w;
    wifi_fallback_start(&w, LIMIT, 0);
    wifi_fallback_got_ip(&w);
    /* A short drop: back before the limit, no access point. */
    CHECK(wifi_fallback_disconnected(&w, 1000) == WIFI_DO_CONNECT);
    quiet(&w, 0, 1000, 1000 + LIMIT - 1);
    CHECK(wifi_fallback_got_ip(&w) == WIFI_DO_NOTHING);
    quiet(&w, 0, 1000 + LIMIT, 2000);
    /* Gone for good: the clock starts at the drop. */
    CHECK(wifi_fallback_disconnected(&w, 2000) == WIFI_DO_CONNECT);
    CHECK(wifi_fallback_disconnected(&w, 2030) == WIFI_DO_CONNECT);
    quiet(&w, 0, 2030, 2000 + LIMIT - 1);
    CHECK(wifi_fallback_tick(&w, 0, 2000 + LIMIT) == WIFI_DO_START_AP);

    /* Linked, but the address went and does not come back. */
    wifi_fallback_start(&w, LIMIT, 0);
    wifi_fallback_got_ip(&w);
    CHECK(wifi_fallback_lost_ip(&w, 500) == WIFI_DO_NOTHING);
    quiet(&w, 0, 500, 500 + LIMIT - 1);
    CHECK(wifi_fallback_tick(&w, 0, 500 + LIMIT) == WIFI_DO_START_AP);
    CHECK(wifi_fallback_lost_ip(&w, 700) == WIFI_DO_NOTHING);
    CHECK(w.phase == WIFI_OWN_AP);
}

static void test_retries(void)
{
    wifi_fallback_t w = on_own_ap();
    int64_t t = LIMIT;
    /* Still missing: one failed try gives the radio straight back. */
    for (int i = 0; i < 3; i++) {
        quiet(&w, 0, t, t + WIFI_RETRY_EVERY_S - 1);
        t += WIFI_RETRY_EVERY_S;
        CHECK(wifi_fallback_tick(&w, 0, t) == WIFI_DO_START_TRY);
        t += 3;
        CHECK(wifi_fallback_disconnected(&w, t) == WIFI_DO_END_TRY);
        CHECK(wifi_fallback_disconnected(&w, t) == WIFI_DO_NOTHING);
        CHECK(w.phase == WIFI_OWN_AP);
    }
    /* A try that never answers ends too. */
    t += WIFI_RETRY_EVERY_S;
    CHECK(wifi_fallback_tick(&w, 0, t) == WIFI_DO_START_TRY);
    quiet(&w, 0, t, t + WIFI_RETRY_LIMIT_S - 1);
    t += WIFI_RETRY_LIMIT_S;
    CHECK(wifi_fallback_tick(&w, 0, t) == WIFI_DO_END_TRY);
    /* The network is back. */
    t += WIFI_RETRY_EVERY_S;
    CHECK(wifi_fallback_tick(&w, 0, t) == WIFI_DO_START_TRY);
    CHECK(wifi_fallback_got_ip(&w) == WIFI_DO_STOP_AP);
    CHECK(w.phase == WIFI_JOINED);
    quiet(&w, 0, t, t + 1000);
}

static void test_phone_keeps_the_access_point(void)
{
    wifi_fallback_t w = on_own_ap();
    int64_t t = LIMIT + 5000;
    quiet(&w, 1, LIMIT, t);
    /* It left: the wait starts over, in case it comes back. */
    quiet(&w, 0, t, t + WIFI_RETRY_EVERY_S - 1);
    t += WIFI_RETRY_EVERY_S;
    CHECK(wifi_fallback_tick(&w, 0, t) == WIFI_DO_START_TRY);
    /* One joins during a try: the try ends at once. */
    CHECK(wifi_fallback_tick(&w, 1, t + 1) == WIFI_DO_END_TRY);
    quiet(&w, 1, t + 1, t + 1000);
}

int main(void)
{
    test_joins();
    test_network_missing();
    test_no_address();
    test_network_lost_later();
    test_retries();
    test_phone_keeps_the_access_point();

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
