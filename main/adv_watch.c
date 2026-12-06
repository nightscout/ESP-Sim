/* See adv_watch.h. SPDX-License-Identifier: GPL-3.0-or-later */
#include "adv_watch.h"

bool adv_watch_due(adv_watch_t *w, bool wanted, bool active, int64_t now)
{
    if (!wanted || active) {
        w->off_since = 0;
        return false;
    }
    if (!w->off_since) {
        w->off_since = now;
        return false;
    }
    if (now - w->off_since < ADV_WATCH_GRACE) {
        return false;
    }
    w->off_since = 0;
    return true;
}
