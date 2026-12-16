/*
 * The simulated Tandem pump's state: what a new pump holds, its clock, its
 * delivery profiles, the alerts and alarms standing on it and its insulin on
 * board. Follows faketandem's pkg/state: pump.go, clock.go, pumptime.go,
 * idp.go, limits.go, notifications.go and iob.go.
 *
 * Insulin amounts that faketandem computes in floating point are computed
 * the same way here, in doubles, so that what is rounded onto the wire
 * rounds alike.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "tandem_internal.h"

/* ---- a pump as faketandem starts one ----------------------------------------- */

void tandem_state_default(tandem_state_t *st)
{
    memset(st, 0, sizeof *st);
    st->magic = TD_STATE_MAGIC;
    st->version = TD_STATE_VERSION;
    strcpy(st->serial, "11223344");
    strcpy(st->pairing_code, "123456");
    st->pairing_state = TD_PAIR_STEP1;
    /* The Mobi's. */
    st->api_major = 3;
    st->api_minor = 5;

    st->profile_rate = 850;
    st->reservoir = 200.0;
    st->battery = 85;
    st->cgm_sensor_type = 1; /* Dexcom G6 */
    st->weight = 70;
    st->total_daily_insulin = 40;
    st->max_bolus = 25000;
    st->max_bolus_default = 10000;
    st->max_basal = 5000;
    st->max_basal_default = 3000;
    st->quick_bolus_enabled = 1;
    st->quick_bolus_units = 500;
    st->quick_bolus_carbs = 2000;
    st->history_next = 1;

    td_idp_profile_t *idp = &st->profiles[0];
    st->n_profiles = 1;
    idp->id = 1;
    memcpy(idp->name, "Profile 1", 9);
    idp->insulin_duration = 300;
    idp->max_bolus = 25000;
    idp->carb_entry = true;
    idp->n_segments = 1;
    idp->segments[0] = (td_idp_segment_t){.basal_rate = 850, .carb_ratio = 10000, .target_bg = 110, .isf = 50};
}

void tandem_state_fresh(tandem_state_t *st, const tandem_io_t *io)
{
    tandem_state_default(st);
    uint8_t r[8];
    io->random(io->ctx, r, sizeof r);
    uint32_t serial = 10000000u + (((uint32_t)r[0] << 16 | (uint32_t)r[1] << 8 | r[2]) % 90000000u);
    snprintf(st->serial, sizeof st->serial, "%08u", (unsigned)serial);
    uint32_t code = ((uint32_t)r[3] << 16 | (uint32_t)r[4] << 8 | r[5]) % 1000000u;
    snprintf(st->pairing_code, sizeof st->pairing_code, "%06u", (unsigned)code);
}

bool tandem_state_valid(const tandem_state_t *st)
{
    if (st->magic != TD_STATE_MAGIC || st->version != TD_STATE_VERSION || strlen(st->pairing_code) != 6 ||
        st->pairing_state > TD_PAIR_STEP2) {
        return false;
    }
    if (st->n_profiles > TD_IDP_PROFILES_MAX || st->n_alerts > TD_ALERTS_MAX || st->history_count > TD_HISTORY_SAVED ||
        st->history_next <= st->history_count) {
        return false;
    }
    for (int i = 0; i < st->n_profiles; i++) {
        if (st->profiles[i].n_segments > TD_IDP_SEGMENTS_MAX) {
            return false;
        }
    }
    return true;
}

/* ---- the clock -------------------------------------------------------------------- */

#define TD_EPOCH_UNIX 1199145600LL /* 2008-01-01T00:00:00Z */

int64_t td_now(const tandem_t *p)
{
    return p->io->now_ms(p->io->ctx);
}

double td_seconds(int64_t ms)
{
    /* As Go's Duration.Seconds: whole seconds, then the fraction. */
    return (double)(ms / 1000) + (double)(ms % 1000 * 1000000) / 1e9;
}

uint32_t tandem_time_since_reset(const tandem_t *p)
{
    int64_t ms = td_now(p) - p->started_ms;
    return ms < 0 ? 0 : (uint32_t)(ms / 1000);
}

uint32_t td_pump_time_at(const tandem_t *p, int64_t ms)
{
    int64_t s = ms / 1000 - TD_EPOCH_UNIX + p->io->utc_offset(p->io->ctx) + p->st.clock_adjust_s;
    return s < 0 ? 0 : (uint32_t)s;
}

uint32_t tandem_pump_time(const tandem_t *p)
{
    return td_pump_time_at(p, td_now(p));
}

int td_pump_minute_at(const tandem_t *p, int64_t ms)
{
    return (int)(td_pump_time_at(p, ms) % 86400 / 60);
}

void td_changed(tandem_t *p)
{
    p->dirty = true;
}

/* ---- basal rates and profiles ------------------------------------------------------- */

double td_profile_rate(const tandem_t *p)
{
    return (double)p->st.profile_rate / 1000;
}

double td_temp_rate(const tandem_t *p)
{
    return td_profile_rate(p) * (double)p->st.temp_percent / 100.0;
}

td_idp_profile_t *td_idp_find(tandem_t *p, int id)
{
    for (int i = 0; i < p->st.n_profiles; i++) {
        if (p->st.profiles[i].id == id) {
            return &p->st.profiles[i];
        }
    }
    return NULL;
}

/* The segment with the latest start at or before this minute of the day; the
 * first if none has started yet. */
int td_idp_segment_in_force(const td_idp_profile_t *idp, int minute)
{
    int active = 0;
    for (int i = 0; i < idp->n_segments; i++) {
        if (idp->segments[i].start_minute <= minute &&
            idp->segments[i].start_minute >= idp->segments[active].start_minute) {
            active = i;
        }
    }
    return active;
}

void td_idp_follow(tandem_t *p, int minute)
{
    const td_idp_profile_t *idp = &p->st.profiles[0];
    if (!p->st.n_profiles || !idp->n_segments) {
        return;
    }
    uint16_t rate = idp->segments[td_idp_segment_in_force(idp, minute)].basal_rate;
    if (rate != p->st.profile_rate) {
        p->st.profile_rate = rate;
        td_changed(p);
    }
}

/* ---- alerts, alarms, reminders, CGM alerts and malfunctions -------------------------- */

uint64_t td_note_bits(const tandem_t *p, td_note_t category)
{
    uint64_t mask = 0;
    for (int i = 0; i < p->st.n_alerts; i++) {
        if (p->st.alerts[i].category == category && p->st.alerts[i].bit < 64) {
            mask |= (uint64_t)1 << p->st.alerts[i].bit;
        }
    }
    return mask;
}

uint32_t td_note_event(td_note_t category)
{
    switch (category) {
    case TD_NOTE_ALARM:
        return TD_QE_ALARM;
    case TD_NOTE_MALFUNCTION:
        return TD_QE_MALFUNCTION;
    case TD_NOTE_REMINDER:
        return TD_QE_REMINDER;
    case TD_NOTE_CGM_ALERT:
        return TD_QE_CGM_ALERT;
    default:
        return TD_QE_ALERT;
    }
}

static const td_alert_t *standing(const tandem_t *p, td_note_t category, unsigned bit)
{
    for (int i = 0; i < p->st.n_alerts; i++) {
        if (p->st.alerts[i].category == category && p->st.alerts[i].bit == bit) {
            return &p->st.alerts[i];
        }
    }
    return NULL;
}

/* The one the pump would show first: a malfunction before an alarm before an
 * alert before a CGM alert before a reminder, and the lowest bit of that kind. */
bool td_note_highest(const tandem_t *p, td_alert_t *out)
{
    static const td_note_t order[] = {TD_NOTE_MALFUNCTION, TD_NOTE_ALARM, TD_NOTE_ALERT, TD_NOTE_CGM_ALERT,
                                      TD_NOTE_REMINDER};
    for (size_t c = 0; c < sizeof order / sizeof order[0]; c++) {
        uint64_t mask = td_note_bits(p, order[c]);
        for (unsigned bit = 0; mask && bit < 64; bit++) {
            if (mask & ((uint64_t)1 << bit)) {
                const td_alert_t *a = standing(p, order[c], bit);
                *out = a ? *a : (td_alert_t){.category = (uint8_t)order[c], .bit = (uint8_t)bit};
                return true;
            }
        }
    }
    return false;
}

bool td_note_raise(tandem_t *p, td_note_t category, uint8_t bit, uint32_t fault_id, td_alert_t *out)
{
    if (category == TD_NOTE_NONE || bit > 63 || standing(p, category, bit)) {
        return false;
    }
    if (p->st.n_alerts == TD_ALERTS_MAX) {
        td_log(p, "no room for another alert: %d stand", TD_ALERTS_MAX);
        return false;
    }
    for (int i = 0; i < p->st.n_alerts; i++) {
        if (p->st.alerts[i].id > p->st.last_alert_id) {
            p->st.last_alert_id = p->st.alerts[i].id;
        }
    }
    td_alert_t *a = &p->st.alerts[p->st.n_alerts++];
    *a = (td_alert_t){.id = ++p->st.last_alert_id, .fault_id = fault_id, .category = (uint8_t)category, .bit = bit};
    *out = *a;
    td_changed(p);
    return true;
}

/* Acknowledged: off the pump, with the record a cleared one leaves. */
void td_note_clear(tandem_t *p, td_note_t category, uint8_t bit)
{
    int64_t now = td_now(p);
    int kept = 0;
    for (int i = 0; i < p->st.n_alerts; i++) {
        td_alert_t a = p->st.alerts[i];
        if (a.category == category && a.bit == bit) {
            td_history_note_cleared(p, &a, now);
        } else {
            p->st.alerts[kept++] = a;
        }
    }
    p->st.n_alerts = (uint8_t)kept;
    td_changed(p);
}

bool tandem_raise(tandem_t *p, td_note_t category, uint8_t bit, uint32_t fault_id)
{
    td_alert_t a;
    if (!td_note_raise(p, category, bit, fault_id, &a)) {
        return false;
    }
    td_history_note_activated(p, &a, td_now(p));
    td_qualifying_event(p, td_note_event(category));
    return true;
}

/* ---- insulin on board ----------------------------------------------------------------- */

#define SWAN_MS (6 * 3600 * 1000LL) /* what Control-IQ counts insulin over */

static int64_t insulin_duration_ms(const tandem_t *p)
{
    if (p->st.n_profiles && p->st.profiles[0].insulin_duration) {
        return (int64_t)p->st.profiles[0].insulin_duration * 60000;
    }
    return 5 * 3600 * 1000LL;
}

/* What is left of a dose that acts, linearly less, over this long. */
static double remaining(const td_iob_dose_t *d, int64_t now, int64_t duration)
{
    int64_t elapsed = now - d->at_ms;
    if (elapsed >= duration) {
        return 0;
    }
    if (elapsed < 0) {
        elapsed = 0;
    }
    return d->units * (1 - (double)elapsed / (double)duration);
}

td_iob_t td_iob_read(const tandem_t *p)
{
    int64_t now = td_now(p), duration = insulin_duration_ms(p);
    td_iob_t r = {.type = p->st.closed_loop ? 1 : 0};
    for (int i = 0; i < p->n_iob_boluses; i++) {
        const td_iob_dose_t *d = &p->iob_boluses[i];
        double left = remaining(d, now, duration);
        if (left > 0) {
            r.mudaliar += left;
            r.mudaliar_total += d->units;
            int64_t until = d->at_ms + duration - now;
            if (until > r.time_remaining_ms) {
                r.time_remaining_ms = until;
            }
        }
        r.swan6hr += remaining(d, now, SWAN_MS);
    }
    for (int i = 0; i < p->n_iob_deviations; i++) {
        r.swan6hr += remaining(&p->iob_deviations[i], now, SWAN_MS);
    }
    if (!(r.swan6hr > 0)) {
        r.swan6hr = 0;
    }
    return r;
}

/* The figure the pump shows: Control-IQ's when it is on. */
double td_iob_displayed(const tandem_t *p)
{
    td_iob_t r = td_iob_read(p);
    return r.type == 1 ? r.swan6hr : r.mudaliar;
}

/* Room for one more: doses that no longer act go first (faketandem keeps a
 * day of them, and reads none older than these), then the oldest. */
static void make_room(td_iob_dose_t *doses, uint8_t *n, int max, int64_t now, int64_t acts_ms)
{
    int kept = 0;
    for (int i = 0; i < *n; i++) {
        if (now - doses[i].at_ms < acts_ms) {
            doses[kept++] = doses[i];
        }
    }
    if (kept == max) {
        memmove(doses, doses + 1, (size_t)(--kept) * sizeof *doses);
    }
    *n = (uint8_t)kept;
}

/* The bolus running, as much of it as is in. */
void td_iob_record_bolus(tandem_t *p)
{
    for (int i = 0; i < p->n_iob_boluses; i++) {
        if (p->iob_boluses[i].bolus_id == p->st.bolus_id) {
            p->iob_boluses[i].units = p->st.bolus_delivered;
            return;
        }
    }
    int64_t acts = insulin_duration_ms(p) > SWAN_MS ? insulin_duration_ms(p) : SWAN_MS;
    if (p->n_iob_boluses == TD_IOB_BOLUSES_MAX) {
        make_room(p->iob_boluses, &p->n_iob_boluses, TD_IOB_BOLUSES_MAX, p->st.bolus_start_ms, acts);
    }
    p->iob_boluses[p->n_iob_boluses++] =
        (td_iob_dose_t){.at_ms = p->st.bolus_start_ms, .units = p->st.bolus_delivered, .bolus_id = p->st.bolus_id};
}

/* Basal above (or, negative, below) the profile's, in five-minute lots. */
void td_iob_record_deviation(tandem_t *p, int64_t at_ms, double units)
{
    if (fabs(units) < 1e-9) {
        return;
    }
    if (p->n_iob_deviations) {
        td_iob_dose_t *last = &p->iob_deviations[p->n_iob_deviations - 1];
        if (at_ms - last->at_ms < TD_BASAL_CYCLE_MS) {
            last->units += units;
            return;
        }
    }
    if (p->n_iob_deviations == TD_IOB_DEVIATIONS_MAX) {
        make_room(p->iob_deviations, &p->n_iob_deviations, TD_IOB_DEVIATIONS_MAX, at_ms, SWAN_MS);
    }
    p->iob_deviations[p->n_iob_deviations++] = (td_iob_dose_t){.at_ms = at_ms, .units = units};
}

/* ---- the body, from the control panel ---------------------------------------------- */

void tandem_set_reservoir(tandem_t *p, double units)
{
    p->st.reservoir = units < 0 ? 0 : units;
    td_changed(p);
}

void tandem_set_battery(tandem_t *p, int percent)
{
    p->st.battery = (uint8_t)(percent < 0 ? 0 : percent > 100 ? 100 : percent);
    td_changed(p);
}
