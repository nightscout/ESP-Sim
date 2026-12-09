/* What the control panel shows of the simulated Tandem pump.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>

#include "tandem_internal.h"

static const char *yes(bool b)
{
    return b ? "true" : "false";
}

size_t tandem_status_json(tandem_t *p, char *out, size_t cap)
{
    const tandem_state_t *st = &p->st;
    const td_cartridge_t *c = &p->cartridge;
    char name[24];
    tandem_name(st, name);
    int64_t now = td_now(p);
    long temp_left = st->temp_active && st->temp_end_ms > now ? (long)((st->temp_end_ms - now) / 1000) : 0;
    double rate = st->suspended ? 0 : st->temp_active ? td_temp_rate(p) : td_profile_rate(p);
    int n = snprintf(out, cap,
                     "{\"name\":\"%s\",\"serial\":\"%s\",\"pairingCode\":\"%s\",\"pairingState\":%u,"
                     "\"paired\":%s,\"connected\":%s,\"session\":%s,\"apiVersion\":\"%u.%u\","
                     "\"timeSinceReset\":%lu,\"reservoir\":%.2f,\"battery\":%u,\"suspended\":%s,"
                     "\"profileRate\":%.3f,\"rate\":%.3f,\"tempActive\":%s,\"tempPercent\":%u,\"tempLeft\":%ld,"
                     "\"bolusActive\":%s,\"bolusTotal\":%.3f,\"bolusDelivered\":%.3f,\"iob\":%.2f,"
                     "\"controlIq\":%s,\"basalCycle\":%s,\"historyRecords\":%lu,\"historyKept\":%lu,\"workflow\":%u,"
                     "\"cartridgeReady\":%s,\"cartridgeLoaded\":%s,\"fillButtonDown\":%s,\"alerts\":[",
                     name, st->serial, st->pairing_code, (unsigned)st->pairing_state, yes(st->paired),
                     yes(p->connected), yes(p->authenticated), (unsigned)st->api_major, (unsigned)st->api_minor,
                     (unsigned long)tandem_time_since_reset(p), st->reservoir, (unsigned)st->battery,
                     yes(st->suspended), td_profile_rate(p), rate, yes(st->temp_active), (unsigned)st->temp_percent,
                     temp_left, yes(st->bolus_active), st->bolus_total / 1000.0, st->bolus_delivered,
                     td_iob_displayed(p), yes(st->closed_loop), yes(st->basal_cycle),
                     (unsigned long)(st->history_next ? st->history_next - 1 : 0),
                     (unsigned long)tandem_history_kept(p), (unsigned)c->workflow,
                     yes(c->ready_to_change), yes(c->loaded), yes(c->fill_button_down));
    for (int i = 0; i < st->n_alerts && n > 0 && (size_t)n < cap; i++) {
        n += snprintf(out + n, cap - (size_t)n, "%s{\"category\":%u,\"bit\":%u}", i ? "," : "",
                      (unsigned)st->alerts[i].category, (unsigned)st->alerts[i].bit);
    }
    if (n > 0 && (size_t)n < cap) {
        n += snprintf(out + n, cap - (size_t)n, "]}");
    }
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}
