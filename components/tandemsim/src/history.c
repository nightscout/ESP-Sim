/*
 * The simulated Tandem pump's history log: the records its events write, and
 * the requests that read them back. Follows faketandem's
 * pkg/state/history_record.go, history_events.go and history_types.go, and
 * pkg/handler/history.go.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <math.h>
#include <string.h>

#include "tandem_internal.h"

/* The record types the pump writes, by pumpX2's ids. */
enum {
    HISTORY_TEMP_RATE_ACTIVATED = 2,
    HISTORY_ALERT_ACTIVATED = 4,
    HISTORY_ALARM_ACTIVATED = 5,
    HISTORY_MALFUNCTION = 6,
    HISTORY_PUMPING_SUSPENDED = 11,
    HISTORY_PUMPING_RESUMED = 12,
    HISTORY_TIME_CHANGED = 13,
    HISTORY_DATE_CHANGE = 14,
    HISTORY_TEMP_RATE_COMPLETED = 15,
    HISTORY_BOLUS_COMPLETED = 20,
    HISTORY_ALERT_CLEARED = 26,
    HISTORY_ALARM_CLEARED = 28,
    HISTORY_CARTRIDGE_FILLED = 33,
    HISTORY_BOLUS_ACTIVATED = 55,
    HISTORY_CANNULA_FILLED = 61,
    HISTORY_TUBING_FILLED = 63,
    HISTORY_DAILY_BASAL = 81,
    HISTORY_CGM_ALERT_ACTIVATED = 171,
    HISTORY_CGM_ALERT_CLEARED = 172,
    HISTORY_CONTROL_IQ_PCM_CHANGE = 230,
    HISTORY_BASAL_DELIVERY = 279,
    HISTORY_SET_TEMP_RATE_RESPONSE = 309,
};

#define PAYLOAD 16

/* One more record, stamped with the pump's clock as it stood at at_ms. */
static void add(tandem_t *p, uint16_t type, int64_t at_ms, const uint8_t payload[PAYLOAD])
{
    tandem_state_t *st = &p->st;
    uint8_t *slot = st->history[st->history_next % TD_HISTORY_SAVED];
    td_put_u16(slot, type & 0x0fff);
    td_put_u32(slot + 2, td_pump_time_at(p, at_ms));
    memcpy(slot + 6, payload, PAYLOAD);
    if (st->history_count < TD_HISTORY_SAVED) {
        st->history_count++;
    }
    if (p->history_ring) {
        memcpy(p->history_ring[st->history_next % p->history_capacity], slot, TD_HISTORY_STORED);
        if (p->history_kept < p->history_capacity) {
            p->history_kept++;
        }
    }
    st->history_next++;
    /* Most records come with a change that is saved at once; the basal
     * cycle's own are saved with the rest of what drifts. */
    p->drifted = true;
}

/* How many of the newest records the pump still has. */
static uint32_t kept(const tandem_t *p)
{
    return p->history_ring ? p->history_kept : p->st.history_count;
}

void tandem_history_ring(tandem_t *p, uint8_t (*ring)[TD_HISTORY_STORED], uint32_t capacity)
{
    const tandem_state_t *st = &p->st;
    if (!ring || capacity < TD_HISTORY_SAVED) {
        return; /* no better than what the saved state holds */
    }
    for (uint32_t seq = st->history_next - st->history_count; seq < st->history_next; seq++) {
        memcpy(ring[seq % capacity], st->history[seq % TD_HISTORY_SAVED], TD_HISTORY_STORED);
    }
    p->history_ring = ring;
    p->history_capacity = capacity;
    p->history_kept = st->history_count;
}

uint32_t tandem_history_kept(const tandem_t *p)
{
    return kept(p);
}

/* The record as it is sent: its sequence number goes in after its time. */
static bool record(const tandem_t *p, uint32_t sequence, uint8_t out[TD_HISTORY_RECORD])
{
    const tandem_state_t *st = &p->st;
    if (sequence >= st->history_next || sequence < st->history_next - kept(p)) {
        return false;
    }
    const uint8_t *slot = p->history_ring ? p->history_ring[sequence % p->history_capacity]
                                          : st->history[sequence % TD_HISTORY_SAVED];
    memcpy(out, slot, 6);
    td_put_u32(out + 6, sequence);
    memcpy(out + 10, slot + 6, PAYLOAD);
    return true;
}

static void put_f32(uint8_t *at, double v)
{
    td_put_f32(at, (float)v);
}

/* ---- what writes a record ----------------------------------------------------------- */

void td_history_bolus_activated(tandem_t *p, uint32_t bolus_id, double units)
{
    uint8_t r[PAYLOAD] = {0};
    td_put_u16(r, (uint16_t)bolus_id);
    put_f32(r + 4, td_iob_displayed(p));
    put_f32(r + 8, units);
    add(p, HISTORY_BOLUS_ACTIVATED, td_now(p), r);
}

void td_history_bolus_completed(tandem_t *p, uint32_t bolus_id, double delivered, double requested, int end_reason)
{
    uint8_t r[PAYLOAD] = {0};
    td_put_u16(r, (uint16_t)end_reason);
    td_put_u16(r + 2, (uint16_t)bolus_id);
    put_f32(r + 4, td_iob_displayed(p));
    put_f32(r + 8, delivered);
    put_f32(r + 12, requested);
    add(p, HISTORY_BOLUS_COMPLETED, td_now(p), r);
}

void td_history_temp_rate_activated(tandem_t *p)
{
    uint8_t r[PAYLOAD] = {0};
    put_f32(r, p->st.temp_percent);
    put_f32(r + 4, td_seconds(p->st.temp_end_ms - p->st.temp_start_ms) * 1000);
    td_put_u16(r + 10, p->st.temp_rate_id);
    add(p, HISTORY_TEMP_RATE_ACTIVATED, td_now(p), r);
}

/* A temp rate that ended at at_ms: by then, with whole minutes of it left if
 * it was stopped. */
void td_history_temp_rate_completed(tandem_t *p, uint16_t temp_rate_id, int64_t end_ms, int64_t at_ms)
{
    uint8_t r[PAYLOAD] = {0};
    int64_t left = end_ms && end_ms > at_ms ? (end_ms - at_ms) / 60000 * 60000 : 0;
    td_put_u16(r + 2, temp_rate_id);
    td_put_u32(r + 4, (uint32_t)left);
    add(p, HISTORY_TEMP_RATE_COMPLETED, at_ms, r);
}

void td_history_set_temp_rate_response(tandem_t *p, uint16_t temp_rate_id)
{
    uint8_t r[PAYLOAD] = {0};
    td_put_u16(r + 2, temp_rate_id);
    add(p, HISTORY_SET_TEMP_RATE_RESPONSE, td_now(p), r);
}

void td_history_suspended(tandem_t *p)
{
    uint8_t r[PAYLOAD] = {0};
    td_put_u32(r, 106);                             /* the state it was in: delivering */
    td_put_u16(r + 4, (uint16_t)(int)p->st.reservoir);
    r[6] = 0;                                       /* stopped by the user */
    r[7] = 15;                                      /* minutes to the resume-pump alarm */
    add(p, HISTORY_PUMPING_SUSPENDED, td_now(p), r);
}

void td_history_resumed(tandem_t *p)
{
    uint8_t r[PAYLOAD] = {0};
    td_put_u32(r, 100);
    td_put_u16(r + 4, (uint16_t)(int)p->st.reservoir);
    add(p, HISTORY_PUMPING_RESUMED, td_now(p), r);
}

void td_history_note_activated(tandem_t *p, const td_alert_t *a, int64_t at_ms)
{
    static const uint16_t types[] = {
        [TD_NOTE_ALERT] = HISTORY_ALERT_ACTIVATED,
        [TD_NOTE_ALARM] = HISTORY_ALARM_ACTIVATED,
        [TD_NOTE_CGM_ALERT] = HISTORY_CGM_ALERT_ACTIVATED,
        [TD_NOTE_MALFUNCTION] = HISTORY_MALFUNCTION,
    };
    if (a->category >= sizeof types / sizeof types[0] || !types[a->category]) {
        return; /* a reminder leaves no record */
    }
    uint8_t r[PAYLOAD] = {0};
    td_put_u32(r, a->bit);
    if (a->category == TD_NOTE_MALFUNCTION) {
        td_put_u32(r + 4, a->fault_id);
    }
    add(p, types[a->category], at_ms, r);
}

void td_history_note_cleared(tandem_t *p, const td_alert_t *a, int64_t at_ms)
{
    static const uint16_t types[] = {
        [TD_NOTE_ALERT] = HISTORY_ALERT_CLEARED,
        [TD_NOTE_ALARM] = HISTORY_ALARM_CLEARED,
        [TD_NOTE_CGM_ALERT] = HISTORY_CGM_ALERT_CLEARED,
    };
    if (a->category >= sizeof types / sizeof types[0] || !types[a->category]) {
        return; /* nor does a reminder dismissed; a malfunction is never cleared */
    }
    uint8_t r[PAYLOAD] = {0};
    td_put_u32(r, a->bit);
    add(p, types[a->category], at_ms, r);
}

/* The clock was set: a record for the time of day if it moved, and one for
 * the day if that did. */
void td_history_clock_set(tandem_t *p, uint32_t prior, uint32_t after)
{
    uint32_t rtc = tandem_time_since_reset(p);
    if (prior % 86400 != after % 86400) {
        uint8_t r[PAYLOAD] = {0};
        td_put_u32(r, prior % 86400 * 1000);
        td_put_u32(r + 4, after % 86400 * 1000);
        td_put_u32(r + 8, rtc);
        add(p, HISTORY_TIME_CHANGED, td_now(p), r);
    }
    if (prior / 86400 != after / 86400) {
        uint8_t r[PAYLOAD] = {0};
        td_put_u32(r, prior / 86400);
        td_put_u32(r + 4, after / 86400);
        td_put_u32(r + 8, rtc);
        add(p, HISTORY_DATE_CHANGE, td_now(p), r);
    }
}

void td_history_basal_delivery(tandem_t *p, int64_t at_ms, int source, int rate, int profile_rate, int algorithm_rate,
                               int temp_rate)
{
    uint8_t r[PAYLOAD] = {0};
    td_put_u16(r, (uint16_t)source);
    td_put_u16(r + 4, (uint16_t)rate);
    td_put_u16(r + 6, (uint16_t)profile_rate);
    td_put_u16(r + 8, (uint16_t)algorithm_rate);
    td_put_u16(r + 10, (uint16_t)temp_rate);
    add(p, HISTORY_BASAL_DELIVERY, at_ms, r);
}

void td_history_daily_basal(tandem_t *p, int64_t at_ms, double daily_total, double last_rate)
{
    uint8_t r[PAYLOAD] = {0};
    put_f32(r, daily_total);
    put_f32(r + 4, last_rate);
    put_f32(r + 8, td_iob_displayed(p));
    r[13] = p->st.battery;
    td_put_u16(r + 14, 3900); /* the cell's millivolts */
    add(p, HISTORY_DAILY_BASAL, at_ms, r);
}

void td_history_pcm_change(tandem_t *p, int64_t at_ms, int pcm, int previous, bool suspended, bool closed_loop)
{
    uint8_t r[PAYLOAD] = {(uint8_t)pcm, (uint8_t)previous, suspended, 1 /* it can calculate */, 1 /* it has a CGM */,
                          closed_loop, 1 /* and the settings closed loop needs */};
    add(p, HISTORY_CONTROL_IQ_PCM_CHANGE, at_ms, r);
}

void td_history_cartridge_filled(tandem_t *p, double units)
{
    uint8_t r[PAYLOAD] = {0};
    td_put_u32(r, (uint32_t)(int)round(units));
    put_f32(r + 4, units);
    add(p, HISTORY_CARTRIDGE_FILLED, td_now(p), r);
}

#define FILL_COMPLETED 3

void td_history_tubing_filled(tandem_t *p, double units)
{
    uint8_t r[PAYLOAD] = {0};
    put_f32(r, units);
    td_put_u32(r + 4, FILL_COMPLETED);
    add(p, HISTORY_TUBING_FILLED, td_now(p), r);
}

void td_history_cannula_filled(tandem_t *p, double units)
{
    uint8_t r[PAYLOAD] = {0};
    put_f32(r, units);
    td_put_u32(r + 4, FILL_COMPLETED);
    add(p, HISTORY_CANNULA_FILLED, td_now(p), r);
}

/* ---- reading it back ---------------------------------------------------------------- */

static void history_log_status(tandem_t *p, const td_request_t *rq)
{
    const tandem_state_t *st = &p->st;
    uint32_t n = kept(p);
    TD_REPLY(p, rq, history_log_status_response, HISTORY_LOG_STATUS_RESPONSE, .num_entries = n,
             .first_sequence_num = n ? st->history_next - n : 0, .last_sequence_num = n ? st->history_next - 1 : 0);
}

/* The records up to start_log, number_of_logs of them, newest first: each
 * in a message of its own on the HISTORY_LOG characteristic, under a stream
 * id the response gives. */
static void history_log(tandem_t *p, const td_request_t *rq)
{
    td_history_log_request_t m;
    if (!td_history_log_request_parse(rq->cargo, rq->len, &m)) {
        return;
    }
    uint32_t count = m.number_of_logs ? (uint8_t)m.number_of_logs : 1;
    uint32_t last = m.start_log, first = last >= count ? last - count + 1 : 1;
    uint8_t stream_id = (uint8_t)++p->history_streams;
    if (!stream_id) {
        stream_id = (uint8_t)++p->history_streams;
    }
    TD_REPLY(p, rq, history_log_response, HISTORY_LOG_RESPONSE, .stream_id = (int8_t)stream_id);
    for (uint32_t seq = last; seq >= first && seq > 0; seq--) {
        uint8_t cargo[2 + TD_HISTORY_RECORD] = {1, stream_id};
        if (record(p, seq, cargo + 2)) {
            td_send(p, TD_HISTORY_LOG_STREAM_RESPONSE, rq->tx_id, cargo, sizeof cargo);
        }
    }
}

const td_handler_t td_handlers_history[] = {
    {TD_HISTORY_LOG_STATUS_REQUEST, true, history_log_status},
    {TD_HISTORY_LOG_REQUEST, true, history_log},
    {TD_MSG_COUNT, false, NULL},
};
