/* See wifi_fallback.h. SPDX-License-Identifier: GPL-3.0-or-later */
#include "wifi_fallback.h"

static wifi_action_t enter(wifi_fallback_t *w, wifi_phase_t phase, int64_t now, wifi_action_t action)
{
    w->phase = phase;
    w->since = now;
    return action;
}

void wifi_fallback_start(wifi_fallback_t *w, int join_limit, int64_t now)
{
    w->join_limit = join_limit;
    enter(w, WIFI_JOINING, now, WIFI_DO_NOTHING);
}

wifi_action_t wifi_fallback_disconnected(wifi_fallback_t *w, int64_t now)
{
    switch (w->phase) {
    case WIFI_JOINED:
        return enter(w, WIFI_JOINING, now, WIFI_DO_CONNECT);
    case WIFI_JOINING:
        return WIFI_DO_CONNECT; /* the clock keeps running */
    case WIFI_RETRY:
        return enter(w, WIFI_OWN_AP, now, WIFI_DO_END_TRY);
    case WIFI_OWN_AP: /* the station being turned off */
    default:
        return WIFI_DO_NOTHING;
    }
}

wifi_action_t wifi_fallback_got_ip(wifi_fallback_t *w)
{
    switch (w->phase) {
    case WIFI_JOINING:
        w->phase = WIFI_JOINED;
        return WIFI_DO_NOTHING;
    case WIFI_RETRY:
        w->phase = WIFI_JOINED;
        return WIFI_DO_STOP_AP;
    case WIFI_JOINED:
    case WIFI_OWN_AP: /* late: the station is already off */
    default:
        return WIFI_DO_NOTHING;
    }
}

wifi_action_t wifi_fallback_lost_ip(wifi_fallback_t *w, int64_t now)
{
    /* Still linked, so there is nothing to connect: DHCP has until the limit. */
    if (w->phase == WIFI_JOINED) {
        enter(w, WIFI_JOINING, now, WIFI_DO_NOTHING);
    }
    return WIFI_DO_NOTHING;
}

wifi_action_t wifi_fallback_tick(wifi_fallback_t *w, int phones, int64_t now)
{
    switch (w->phase) {
    case WIFI_JOINING:
        /* By the clock, not by failed joins: a join that gets no address
         * never fails. */
        if (now - w->since >= w->join_limit) {
            return enter(w, WIFI_OWN_AP, now, WIFI_DO_START_AP);
        }
        break;
    case WIFI_OWN_AP:
        if (phones > 0) {
            w->since = now;
        } else if (now - w->since >= WIFI_RETRY_EVERY_S) {
            return enter(w, WIFI_RETRY, now, WIFI_DO_START_TRY);
        }
        break;
    case WIFI_RETRY:
        /* A phone that just joined keeps the access point. */
        if (phones > 0 || now - w->since >= WIFI_RETRY_LIMIT_S) {
            return enter(w, WIFI_OWN_AP, now, WIFI_DO_END_TRY);
        }
        break;
    case WIFI_JOINED:
    default:
        break;
    }
    return WIFI_DO_NOTHING;
}
