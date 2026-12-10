/* Keeps an advertising set on air: whether to start it again now. Pure C,
 * host-tested (test/host/test_radio.c).
 *
 * A set is meant to be on when its device wants a link and has room for one.
 * The controller ends a set when a central connects; if that link never comes
 * up (0x3E: failed to establish), no connect event follows and nothing else
 * starts the set again. So once a second the radio asks: the set is wanted,
 * nothing is connected on it and it is off: after a grace (a real connect
 * event may still be on its way), start it again.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define ADV_WATCH_GRACE 3 /* seconds */

typedef struct {
    int64_t off_since; /* 0: not seen off while wanted */
    bool no_link;      /* the set last ended with no link to come: no grace */
} adv_watch_t;

/* A set ended (BLE_GAP_EVENT_ADV_COMPLETE): reason 0 is a central's
 * connection, whose connect event follows; anything else (BLE_HS_EPREEMPTED,
 * 29: a pairing changed the controller's address list, which stops every set;
 * a timeout) means no link is coming. Returns whether to start the set again
 * at once (NimBLE reports the preemption once it is over), and tells the
 * watch so that it does not wait its grace either. */
bool adv_watch_ended(adv_watch_t *w, int reason);

/* wanted: the device wants a link and has room; active: the set is on air.
 * True: start it again now (and the watch starts over). */
bool adv_watch_due(adv_watch_t *w, bool wanted, bool active, int64_t now);
