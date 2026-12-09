/*
 * The simulated Tandem pump delivering: a bolus going in, a temp rate
 * running out, basal wearing the reservoir down, the battery draining, and
 * the alerts those raise, a tick at a time; and the five-minute basal cycle
 * with its history records. Follows faketandem's pkg/state: simulator.go,
 * delivery.go and basal_cycle.go, and the state changes of
 * pkg/handler/router.go.
 *
 * Nothing is delivered: these are numbers.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <math.h>
#include <string.h>

#include "tandem_internal.h"

/* How fast a bolus goes in. A Mobi is slower, about 1/28.7 U/s. */
#define BOLUS_UNITS_PER_SECOND 0.05

/* A clock that moved this far between two ticks was set, not lived through:
 * nothing is delivered for the gap. */
#define TICK_GAP_MAX_MS (3600 * 1000LL)

/* State that only drifts (the reservoir, a bolus's progress) is saved this often. */
#define SAVE_EVERY_MS (5 * 60 * 1000LL)

void td_qualifying_event(tandem_t *p, uint32_t bits)
{
    if (!p->connected || !p->subscribed[TD_CHR_QUALIFYING_EVENTS]) {
        return;
    }
    uint8_t b[4];
    td_put_u32(b, bits);
    p->io->notify(p->io->ctx, TD_CHR_QUALIFYING_EVENTS, b, sizeof b);
}

static void use_insulin(tandem_t *p, double units)
{
    p->st.reservoir -= units;
    if (p->st.reservoir < 0) {
        p->st.reservoir = 0;
    }
    p->drifted = true;
}

/* ---- the five-minute basal cycle ------------------------------------------------------ */

enum { CYCLE_GROWTH, CYCLE_DAILY_RECORD };
enum { SOURCE_SUSPENDED, SOURCE_PROFILE, SOURCE_TEMP, SOURCE_CONTROL_IQ };
enum { PCM_NO_CONTROL, PCM_OPEN_LOOP, PCM_NO_CGM, PCM_CLOSED_LOOP };

#define GROWTH_DELAY_MS 10000       /* the day's total grows this long after a cycle starts */
#define DAILY_RECORD_DELAY_MS 90000 /* and its DailyBasal record follows */
#define CYCLE_HOURS (5.0 / 60.0)

static int current_pcm(const tandem_t *p)
{
    return p->st.suspended ? PCM_NO_CONTROL : p->st.closed_loop ? PCM_CLOSED_LOOP : PCM_OPEN_LOOP;
}

static void pcm_change(tandem_t *p, int64_t at_ms, int pcm, bool suspended)
{
    td_history_pcm_change(p, at_ms, pcm, p->cycle.pcm, suspended, p->st.closed_loop);
    p->cycle.pcm = (uint8_t)pcm;
}

/* The profile's rate follows the clock into a new segment only while the
 * cycle runs, and only at a boundary or a change. */
static void follow_profile_at(tandem_t *p, int64_t at_ms)
{
    if (!p->st.n_profiles || !p->st.profiles[0].n_segments) {
        return;
    }
    int minute = td_pump_minute_at(p, at_ms);
    int segment = td_idp_segment_in_force(&p->st.profiles[0], minute);
    if (segment != p->cycle.segment) {
        p->cycle.segment = (int8_t)segment;
        td_idp_follow(p, minute);
    }
}

static void cycle_event(tandem_t *p, int64_t at_ms, uint8_t kind, double units)
{
    td_basal_cycle_t *c = &p->cycle;
    if (c->n_events == TD_CYCLE_EVENTS_MAX) {
        td_log(p, "the basal cycle has %d events waiting: one dropped", TD_CYCLE_EVENTS_MAX);
        return;
    }
    /* Kept in time order; of two at one time, the earlier written first. */
    int i = c->n_events++;
    while (i > 0 && c->events[i - 1].at_ms > at_ms) {
        c->events[i] = c->events[i - 1];
        i--;
    }
    c->events[i] = (td_cycle_event_t){.at_ms = at_ms, .units = units, .kind = kind};
}

/* A boundary: the record of what the next five minutes deliver, and their insulin. */
static void write_cycle(tandem_t *p, int64_t at_ms)
{
    td_basal_cycle_t *c = &p->cycle;
    follow_profile_at(p, at_ms);
    bool suspended = p->st.suspended, closed_loop = p->st.closed_loop;
    int profile = p->st.profile_rate;
    if (closed_loop && !suspended && c->pcm != PCM_CLOSED_LOOP) {
        pcm_change(p, at_ms, PCM_CLOSED_LOOP, suspended);
    }
    int source = SOURCE_PROFILE, rate = profile;
    if (suspended) {
        source = SOURCE_SUSPENDED;
        rate = 0;
    } else if (closed_loop) {
        source = SOURCE_CONTROL_IQ; /* whose algorithm, here, asks for the profile's rate */
    } else if (p->st.temp_active) {
        source = SOURCE_TEMP;
        rate = (int)round((double)profile * (double)p->st.temp_percent / 100);
    }
    td_history_basal_delivery(p, at_ms, source, rate, profile, source == SOURCE_CONTROL_IQ ? rate : 0,
                              source == SOURCE_TEMP ? rate : 0);

    c->rate = (double)rate / 1000;
    double units = c->rate * CYCLE_HOURS;
    p->st.reservoir = p->st.reservoir - units > 0 ? p->st.reservoir - units : 0;
    td_iob_record_deviation(p, at_ms, units - (double)profile / 1000 * CYCLE_HOURS);
    if (suspended) {
        c->crossed_while_suspended = true;
    }
    c->next_ms = at_ms + TD_BASAL_CYCLE_MS;
    cycle_event(p, at_ms + GROWTH_DELAY_MS, CYCLE_GROWTH, units);
    cycle_event(p, at_ms + DAILY_RECORD_DELAY_MS, CYCLE_DAILY_RECORD, 0);
    if (at_ms > c->through_ms) {
        c->through_ms = at_ms;
    }
}

static void apply_cycle_event(tandem_t *p, const td_cycle_event_t *e)
{
    td_basal_cycle_t *c = &p->cycle;
    int64_t day = td_pump_time_at(p, e->at_ms) / 86400;
    if (day != c->daily_day) {
        c->daily_day = day;
        c->daily_total = 0;
    }
    if (e->kind == CYCLE_GROWTH) {
        c->daily_total += e->units;
    } else {
        td_history_daily_basal(p, e->at_ms, c->daily_total, c->rate);
    }
    if (e->at_ms > c->through_ms) {
        c->through_ms = e->at_ms;
    }
}

static bool take_temp_rate(tandem_t *p, int64_t at_ms)
{
    if (!p->st.temp_active) {
        return false;
    }
    p->st.temp_active = false;
    td_history_temp_rate_completed(p, p->st.temp_rate_id, p->st.temp_end_ms, at_ms);
    return true;
}

/* Everything the cycle owes up to a moment, in the order it fell due: temp
 * rates running out (when asked to end them), the day's total and its
 * record, and boundaries. Returns how many temp rates ran out. */
static int cycle_advance(tandem_t *p, int64_t until_ms, bool expire_temps)
{
    td_basal_cycle_t *c = &p->cycle;
    int expired = 0;
    for (;;) {
        enum { DONE, TEMP_EXPIRY, EVENT, BOUNDARY } step = DONE;
        int64_t at = until_ms;
        if (expire_temps && p->st.temp_active && p->st.temp_end_ms && p->st.temp_end_ms <= until_ms) {
            step = TEMP_EXPIRY;
            at = p->st.temp_end_ms;
        }
        if (c->n_events && c->events[0].at_ms <= until_ms && (step == DONE || c->events[0].at_ms < at)) {
            step = EVENT;
            at = c->events[0].at_ms;
        }
        if (c->next_ms <= until_ms && (step == DONE || c->next_ms < at)) {
            step = BOUNDARY;
            at = c->next_ms;
        }
        switch (step) {
        case TEMP_EXPIRY:
            expired += take_temp_rate(p, at);
            break;
        case EVENT: {
            td_cycle_event_t e = c->events[0];
            memmove(c->events, c->events + 1, (size_t)(--c->n_events) * sizeof c->events[0]);
            apply_cycle_event(p, &e);
            break;
        }
        case BOUNDARY:
            write_cycle(p, at);
            break;
        default:
            if (until_ms > c->through_ms) {
                c->through_ms = until_ms;
            }
            follow_profile_at(p, until_ms);
            return expired;
        }
    }
}

void td_cycle_advance(tandem_t *p)
{
    if (p->st.basal_cycle) {
        cycle_advance(p, td_now(p), true);
    }
}

static void cycle_start(tandem_t *p)
{
    td_basal_cycle_t *c = &p->cycle;
    int64_t now = td_now(p);
    c->pcm = (uint8_t)current_pcm(p);
    c->segment = -1;
    if (p->st.n_profiles && p->st.profiles[0].n_segments) {
        c->segment = (int8_t)td_idp_segment_in_force(&p->st.profiles[0], td_pump_minute_at(p, now));
    }
    c->crossed_while_suspended = false;
    c->through_ms = now;
    c->next_ms = now;
    cycle_advance(p, now, true);
}

void tandem_set_basal_cycle(tandem_t *p, bool on)
{
    if (on == p->st.basal_cycle) {
        return;
    }
    p->st.basal_cycle = on;
    td_changed(p);
    if (on) {
        cycle_start(p);
    } else {
        p->cycle.n_events = 0;
    }
}

/* What a restart leaves of the cycle: the day's total starts again, and a
 * cycle that was on writes its next record at once. */
void td_delivery_init(tandem_t *p)
{
    p->last_tick_ms = td_now(p);
    p->saved_ms = p->last_tick_ms;
    p->cycle.daily_day = -1;
    p->cycle.segment = -1;
    p->cycle.pcm = PCM_OPEN_LOOP;
    if (p->st.basal_cycle) {
        cycle_start(p);
    }
}

/* ---- boluses ---------------------------------------------------------------------------- */

void td_bolus_start(tandem_t *p, uint32_t bolus_id, uint32_t milliunits, int8_t type_bitmask)
{
    tandem_state_t *st = &p->st;
    st->bolus_active = true;
    st->bolus_total = milliunits;
    st->bolus_delivered = 0;
    st->bolus_start_ms = td_now(p);
    st->bolus_id = bolus_id;
    st->bolus_source = TD_BOLUS_SOURCE_BLUETOOTH;
    st->bolus_type = type_bitmask;
    /* The ids the pump hands out stay ahead of any it was given. */
    if (bolus_id > st->next_bolus_id) {
        st->next_bolus_id = bolus_id;
    }
    td_history_bolus_activated(p, bolus_id, (double)milliunits / 1000.0);
    td_changed(p);
    td_qualifying_event(p, TD_QE_BOLUS_CHANGE);
}

static void bolus_ended(tandem_t *p, int end_reason)
{
    tandem_state_t *st = &p->st;
    st->bolus_active = false;
    st->last_bolus_valid = true;
    st->last_bolus_id = st->bolus_id;
    st->last_bolus_requested = st->bolus_total;
    st->last_bolus_delivered = st->bolus_delivered;
    st->last_bolus_source = st->bolus_source;
    st->last_bolus_type = st->bolus_type;
    st->last_bolus_end_reason = (uint8_t)end_reason;
    st->last_bolus_end_ms = td_now(p);
    st->last_bolus_since_reset = tandem_time_since_reset(p);
    td_history_bolus_completed(p, st->bolus_id, st->bolus_delivered, (double)st->bolus_total / 1000.0, end_reason);
    td_changed(p);
}

/* Cut short: what went in by the last tick is what was delivered. */
bool td_bolus_stop(tandem_t *p)
{
    if (!p->st.bolus_active) {
        return false;
    }
    bolus_ended(p, TD_BOLUS_STOPPED);
    return true;
}

static void bolus_tick(tandem_t *p, int64_t now)
{
    tandem_state_t *st = &p->st;
    if (!st->bolus_active) {
        return;
    }
    double elapsed = td_seconds(now - st->bolus_start_ms), total = (double)st->bolus_total / 1000.0;
    if (elapsed < 0) {
        elapsed = 0;
    }
    double expected = BOLUS_UNITS_PER_SECOND * elapsed;
    if (expected > total) {
        expected = total;
    }
    double before = st->bolus_delivered;
    st->bolus_delivered = expected;
    td_iob_record_bolus(p);
    if (st->bolus_delivered - before > 0) {
        use_insulin(p, st->bolus_delivered - before);
    }
    if (st->bolus_delivered >= total) {
        /* The phone hears of it before the pump has written it down. */
        st->bolus_active = false;
        td_qualifying_event(p, TD_QE_BOLUS_CHANGE);
        bolus_ended(p, TD_BOLUS_COMPLETED);
    }
}

/* ---- temp rates, suspending and resuming ------------------------------------------------ */

/* A temp rate ended at a moment, now or (run out) before: basal is the
 * profile's again from there. */
bool td_temp_rate_end(tandem_t *p, int64_t at_ms)
{
    if (p->st.basal_cycle) {
        cycle_advance(p, at_ms, false);
    }
    if (!take_temp_rate(p, at_ms)) {
        return false;
    }
    td_changed(p);
    return true;
}

void td_temp_rate_set(tandem_t *p, uint8_t percent, int minutes, uint16_t temp_rate_id)
{
    tandem_state_t *st = &p->st;
    int64_t now = td_now(p);
    if (st->temp_rate_id != temp_rate_id) {
        td_temp_rate_end(p, now);
    }
    td_cycle_advance(p);
    st->temp_active = true;
    st->temp_percent = percent;
    st->temp_start_ms = now;
    st->temp_end_ms = now + (int64_t)minutes * 60000;
    st->temp_rate_id = temp_rate_id;
    td_history_temp_rate_activated(p);
    if (st->basal_cycle) {
        td_history_set_temp_rate_response(p, temp_rate_id);
    }
    td_changed(p);
    td_qualifying_event(p, TD_QE_BASAL_CHANGE);
}

/* Stopped by the phone. The phone is told basal changed whether or not a
 * temp rate was running. */
void td_temp_rate_stop(tandem_t *p)
{
    tandem_state_t *st = &p->st;
    if (st->temp_rate_id != 0) {
        td_temp_rate_end(p, td_now(p));
    }
    td_cycle_advance(p);
    st->temp_active = false;
    st->temp_percent = 0;
    st->temp_start_ms = st->temp_end_ms = 0;
    st->temp_rate_id = 0;
    td_changed(p);
    td_qualifying_event(p, TD_QE_BASAL_CHANGE);
}

/* The whole stop: a bolus going in and a temp rate running end with it, each
 * with its record and its word to the phone. */
void td_suspend(tandem_t *p)
{
    int64_t now = td_now(p);
    td_cycle_advance(p);
    if (p->st.suspended) {
        return;
    }
    p->st.suspended = true;
    bool bolus = td_bolus_stop(p);
    bool temp = td_temp_rate_end(p, now);
    td_history_suspended(p);
    if (p->st.basal_cycle) {
        p->cycle.crossed_while_suspended = false;
        pcm_change(p, now, PCM_NO_CONTROL, true);
    }
    td_changed(p);
    if (bolus) {
        td_qualifying_event(p, TD_QE_BOLUS_CHANGE);
    }
    if (temp) {
        td_qualifying_event(p, TD_QE_BASAL_CHANGE);
    }
    td_qualifying_event(p, TD_QE_PUMP_SUSPEND);
}

void td_resume(tandem_t *p)
{
    int64_t now = td_now(p);
    td_cycle_advance(p);
    if (!p->st.suspended) {
        return;
    }
    p->st.suspended = false;
    td_history_resumed(p);
    if (p->st.basal_cycle) {
        pcm_change(p, now, current_pcm(p), false);
        /* A cycle that began suspended delivered nothing: a new one starts here. */
        if (p->cycle.crossed_while_suspended) {
            p->cycle.crossed_while_suspended = false;
            p->cycle.next_ms = now;
            write_cycle(p, now);
        }
    }
    td_changed(p);
    td_qualifying_event(p, TD_QE_PUMP_RESUME);
}

/* Control-IQ on or off. With the cycle on the switch is the pump's: turning
 * it on ends a running temp rate, and the change is written down. */
void td_closed_loop_set(tandem_t *p, bool on)
{
    int64_t now = td_now(p);
    td_cycle_advance(p);
    bool changed = p->st.closed_loop != on;
    p->st.closed_loop = on;
    td_changed(p);
    if (!changed || !p->st.basal_cycle) {
        return;
    }
    if (on) {
        td_temp_rate_end(p, now);
    }
    if (!p->st.suspended && current_pcm(p) != p->cycle.pcm) {
        pcm_change(p, now, current_pcm(p), false);
    }
}

/* ---- a tick ------------------------------------------------------------------------------- */

static void temp_rate_tick(tandem_t *p, int64_t now)
{
    if (p->st.temp_active && now > p->st.temp_end_ms && td_temp_rate_end(p, p->st.temp_end_ms)) {
        td_qualifying_event(p, TD_QE_BASAL_CHANGE);
    }
}

/* Without the cycle, basal goes in smoothly. */
static void basal_tick(tandem_t *p, int64_t now, int64_t elapsed_ms)
{
    double profile = td_profile_rate(p), rate = p->st.temp_active ? td_temp_rate(p) : profile;
    if (p->st.suspended) {
        rate = 0;
    }
    double seconds = td_seconds(elapsed_ms), delivered = rate / 3600.0 * seconds;
    use_insulin(p, delivered);
    td_iob_record_deviation(p, now, delivered - profile / 3600.0 * seconds);
}

/* A week from full to empty. */
static void battery_tick(tandem_t *p, int64_t elapsed_ms)
{
    p->battery_drain += 100.0 / (7.0 * 24.0 * 3600.0) * td_seconds(elapsed_ms);
    int whole = (int)p->battery_drain;
    if (!whole) {
        return;
    }
    p->battery_drain -= (double)whole;
    p->st.battery = (uint8_t)(whole > p->st.battery ? 0 : p->st.battery - whole);
    p->drifted = true;
}

static void raise_alert(tandem_t *p, uint8_t bit)
{
    td_alert_t a;
    if (td_note_raise(p, TD_NOTE_ALERT, bit, 0, &a)) {
        td_history_note_activated(p, &a, td_now(p));
        td_qualifying_event(p, TD_QE_ALERT);
    }
}

/* Each alert is raised once, as the level falls through its threshold. */
static void alerts_tick(tandem_t *p)
{
    if (p->st.reservoir >= 20.0) {
        p->low_reservoir_raised = false;
    } else if (!p->low_reservoir_raised) {
        p->low_reservoir_raised = true;
        raise_alert(p, TD_ALERT_LOW_INSULIN);
        td_qualifying_event(p, TD_QE_REMAINING_INSULIN);
    }
    if (p->st.battery >= 20) {
        p->low_battery_raised = false;
    } else if (!p->low_battery_raised) {
        p->low_battery_raised = true;
        raise_alert(p, TD_ALERT_LOW_POWER);
        td_qualifying_event(p, TD_QE_BATTERY);
    }
}

void tandem_tick(tandem_t *p)
{
    int64_t now = td_now(p), elapsed = now - p->last_tick_ms;
    p->last_tick_ms = now;
    if (elapsed < 0 || elapsed > TICK_GAP_MAX_MS) {
        /* The board's clock was set. The cycle keeps what was left of its five minutes. */
        td_basal_cycle_t *c = &p->cycle;
        int64_t left = c->next_ms - c->through_ms;
        c->through_ms = now;
        c->next_ms = now + (left < 0 || left > TD_BASAL_CYCLE_MS ? 0 : left);
        c->n_events = 0;
        elapsed = 0;
    }
    bolus_tick(p, now);
    temp_rate_tick(p, now);
    if (p->st.basal_cycle) {
        for (int expired = cycle_advance(p, now, true); expired > 0; expired--) {
            td_qualifying_event(p, TD_QE_BASAL_CHANGE);
        }
    } else {
        basal_tick(p, now, elapsed);
    }
    battery_tick(p, elapsed);
    alerts_tick(p);
    td_cartridge_tick(p);

    if (p->io->save && (p->dirty || (p->drifted && now - p->saved_ms >= SAVE_EVERY_MS))) {
        p->dirty = p->drifted = false;
        p->saved_ms = now;
        p->io->save(p->io->ctx, &p->st);
    }
}
