/* When to give up on the saved Wi-Fi network and run the board's own access
 * point, and when to look for the saved one again. Pure C, host-tested
 * (test/host/test_wifi.c); panel.c carries out the actions.
 *
 * The board has one radio. A station that keeps looking for a network that is
 * not there takes it off the access point's channel, and phones cannot see or
 * join the access point. So the two take turns: the station has the radio
 * until the timeout, then the access point has it, with one short try for the
 * saved network now and then while no phone is on the access point.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define WIFI_RETRY_EVERY_S 120 /* on the access point, with no phone on it */
#define WIFI_RETRY_LIMIT_S 20  /* one try: a scan, the join and an address */

typedef enum {
    WIFI_JOINING, /* the station alone, trying */
    WIFI_JOINED,  /* the station alone, with an address */
    WIFI_OWN_AP,  /* the access point alone */
    WIFI_RETRY,   /* the access point, and one try by the station */
} wifi_phase_t;

typedef enum {
    WIFI_DO_NOTHING,
    WIFI_DO_CONNECT,    /* try the saved network again */
    WIFI_DO_START_AP,   /* station off, access point on */
    WIFI_DO_START_TRY,  /* station on beside the access point */
    WIFI_DO_END_TRY,    /* station off, access point stays */
    WIFI_DO_STOP_AP,    /* joined: access point off, station stays */
} wifi_action_t;

typedef struct {
    wifi_phase_t phase;
    int64_t since;  /* seconds: when the phase, or the quiet on the access point, began */
    int join_limit; /* seconds */
} wifi_fallback_t;

/* The station starts on a saved network. */
void wifi_fallback_start(wifi_fallback_t *w, int join_limit, int64_t now);

/* Each event returns what to do about it. */
wifi_action_t wifi_fallback_disconnected(wifi_fallback_t *w, int64_t now);
wifi_action_t wifi_fallback_got_ip(wifi_fallback_t *w);
wifi_action_t wifi_fallback_lost_ip(wifi_fallback_t *w, int64_t now);

/* Once a second. phones: how many are on the access point. */
wifi_action_t wifi_fallback_tick(wifi_fallback_t *w, int phones, int64_t now);
