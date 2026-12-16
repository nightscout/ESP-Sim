/*
 * The simulated Tandem pump's control requests: boluses, temp rates,
 * suspending and resuming, the clock, dismissing a notification, and the
 * requests that are only acknowledged. Follows faketandem's pkg/handler:
 * bolus.go, pump_control.go, time.go, control.go and dismiss_notification.go,
 * with the refusals of pkg/state/refusals.go as faketandem starts with them.
 *
 * Like faketandem the pump acts on a request first and answers it after, so
 * the qualifying events of what it did reach the phone before its response.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <math.h>
#include <string.h>

#include "tandem_internal.h"

/* ---- boluses ------------------------------------------------------------------------------ */

#define NACK_INVALID_PUMPING_STATE 1

/* No bolus while one is going in, nor while delivery is suspended. */
static bool busy(const tandem_t *p)
{
    return p->st.bolus_active || p->st.suspended;
}

static void bolus_permission(tandem_t *p, const td_request_t *rq)
{
    if (busy(p)) {
        TD_REPLY(p, rq, bolus_permission_response, BOLUS_PERMISSION_RESPONSE, .status = 1,
                 .nack_reason_id = NACK_INVALID_PUMPING_STATE);
        return;
    }
    td_changed(p);
    TD_REPLY(p, rq, bolus_permission_response, BOLUS_PERMISSION_RESPONSE, .bolus_id = (uint16_t)++p->st.next_bolus_id);
}

/* What a bolus calculator starts from. All of it is made up but the insulin
 * on board. */
static void bolus_calc_data_snapshot(tandem_t *p, const td_request_t *rq)
{
    /* faketandem takes a bolus id for each of these (to log it): the ids a
     * BolusPermissionRequest gets afterwards have to match. */
    p->st.next_bolus_id++;
    td_changed(p);
    TD_REPLY(p, rq, bolus_calc_data_snapshot_response, BOLUS_CALC_DATA_SNAPSHOT_RESPONSE, .correction_factor = 50,
             .iob = (uint32_t)(int64_t)round(td_iob_displayed(p) * 1000), .cartridge_remaining_insulin = 20000,
             .target_bg = 100, .isf = 50, .carb_entry_enabled = true, .carb_ratio = 12000, .max_bolus_amount = 25000,
             .max_bolus_hourly_total = 25000, .is_autopop_allowed = true);
}

static void initiate_bolus(tandem_t *p, const td_request_t *rq)
{
    td_initiate_bolus_request_t m;
    if (!td_initiate_bolus_request_parse(rq->cargo, rq->len, &m) || m.total_volume == 0) {
        return;
    }
    if (m.total_volume > p->st.max_bolus || busy(p)) {
        TD_REPLY(p, rq, initiate_bolus_response, INITIATE_BOLUS_RESPONSE, .status = 1, .bolus_id = m.bolus_id,
                 .status_type_id = 1);
        return;
    }
    td_bolus_start(p, m.bolus_id, m.total_volume, m.bolus_type_bitmask);
    TD_REPLY(p, rq, initiate_bolus_response, INITIATE_BOLUS_RESPONSE, .bolus_id = m.bolus_id);
}

/* Answered alike whether or not a bolus was going in, with the id of the
 * last one that was. */
static void cancel_bolus(tandem_t *p, const td_request_t *rq)
{
    if (td_bolus_stop(p)) {
        td_qualifying_event(p, TD_QE_BOLUS_CHANGE);
    }
    TD_REPLY(p, rq, cancel_bolus_response, CANCEL_BOLUS_RESPONSE, .bolus_id = (uint16_t)p->st.bolus_id);
}

/* ---- temp rates --------------------------------------------------------------------------- */

#define TEMP_RATE_PERCENT_MAX 250
#define TEMP_RATE_MINUTES_MIN 15
#define TEMP_RATE_MINUTES_MAX (72 * 60)
#define TEMP_RATE_MINIMUM 100 /* milliunits an hour: the least a temp rate above 0% may come to */

static void reply_set_temp_rate(tandem_t *p, const td_request_t *rq, uint8_t status, uint16_t temp_rate_id)
{
    uint8_t cargo[TD_SIZE_SET_TEMP_RATE_RESPONSE] = {status};
    td_put_u16(cargo + 1, temp_rate_id);
    td_reply(p, rq, TD_SET_TEMP_RATE_RESPONSE, cargo, sizeof cargo);
}

/* SetTempRateRequest: milliseconds (4 bytes), percent (2). */
static void set_temp_rate(tandem_t *p, const td_request_t *rq)
{
    int minutes = (int)(td_u32(rq->cargo) / 1000 / 60), percent = td_u16(rq->cargo + 4);
    double rate = td_profile_rate(p) * (double)percent / 100.0;
    /* Refused: outside what a pump takes; under Control-IQ, which takes no
     * temp rate from the phone; while one runs, which is to be stopped first;
     * below the pump's least rate, or above its basal limit. */
    if (percent > TEMP_RATE_PERCENT_MAX || minutes < TEMP_RATE_MINUTES_MIN || minutes > TEMP_RATE_MINUTES_MAX ||
        p->st.closed_loop || p->st.temp_active || (percent > 0 && round(rate * 1000) < TEMP_RATE_MINIMUM) ||
        round(rate * 1000) > (double)p->st.max_basal) {
        reply_set_temp_rate(p, rq, 1, 0);
        return;
    }
    uint16_t id = ++p->st.next_temp_rate_id;
    td_temp_rate_set(p, (uint8_t)percent, minutes, id);
    reply_set_temp_rate(p, rq, 0, id);
}

/* Answered with the id of the last temp rate set, running or not. */
static void stop_temp_rate(tandem_t *p, const td_request_t *rq)
{
    uint16_t id = p->st.temp_rate_id;
    td_temp_rate_stop(p);
    TD_REPLY(p, rq, stop_temp_rate_response, STOP_TEMP_RATE_RESPONSE, .temp_rate_id = id);
}

/* ---- suspending and resuming ---------------------------------------------------------------- */

static void suspend_pumping(tandem_t *p, const td_request_t *rq)
{
    td_suspend(p);
    td_reply_status(p, rq, TD_SUSPEND_PUMPING_RESPONSE, 0);
}

/* A resume-pump alarm stands until it is dismissed, and until then the pump
 * stays suspended. */
static void resume_pumping(tandem_t *p, const td_request_t *rq)
{
    uint64_t blocking = (uint64_t)1 << TD_ALARM_RESUME_PUMP | (uint64_t)1 << TD_ALARM_RESUME_PUMP2;
    if (p->st.suspended && (td_note_bits(p, TD_NOTE_ALARM) & blocking)) {
        td_reply_status(p, rq, TD_RESUME_PUMPING_RESPONSE, 1);
        return;
    }
    td_resume(p);
    td_reply_status(p, rq, TD_RESUME_PUMPING_RESPONSE, 0);
}

/* ---- the clock ---------------------------------------------------------------------------- */

/* The pump keeps the time it is given from here on, whatever the board's is. */
static void change_time_date(tandem_t *p, const td_request_t *rq)
{
    td_change_time_date_request_t m;
    if (!td_change_time_date_request_parse(rq->cargo, rq->len, &m) || m.tandem_epoch_time == 0) {
        return;
    }
    uint32_t prior = tandem_pump_time(p);
    p->st.clock_adjust_s += (int32_t)((int64_t)m.tandem_epoch_time - (int64_t)prior);
    td_history_clock_set(p, prior, tandem_pump_time(p));
    td_changed(p);
    td_reply_status(p, rq, TD_CHANGE_TIME_DATE_RESPONSE, 0);
}

/* ---- notifications ------------------------------------------------------------------------- */

/* An alert, alarm, reminder or CGM alert acknowledged from the phone. A
 * malfunction cannot be. */
static void dismiss_notification(tandem_t *p, const td_request_t *rq)
{
    td_dismiss_notification_request_t m;
    if (!td_dismiss_notification_request_parse(rq->cargo, rq->len, &m)) {
        return;
    }
    /* pumpX2's AamType: td_note_t's, less one. */
    td_note_t category = (td_note_t)(m.notification_type_id + 1);
    if (m.notification_type_id >= TD_NOTE_MALFUNCTION - 1 || m.notification_id > 63) {
        td_reply_status(p, rq, TD_DISMISS_NOTIFICATION_RESPONSE, 1);
        return;
    }
    td_note_clear(p, category, (uint8_t)m.notification_id);
    td_reply_status(p, rq, TD_DISMISS_NOTIFICATION_RESPONSE, 0);
}

/* ---- the CGM ------------------------------------------------------------------------------ */

static void set_sensor_type(tandem_t *p, const td_request_t *rq)
{
    p->st.cgm_sensor_type = rq->cargo[0];
    td_changed(p);
    TD_REPLY(p, rq, set_sensor_type_response, SET_SENSOR_TYPE_RESPONSE, .status = 0);
}

static void stream_data_readiness(tandem_t *p, const td_request_t *rq)
{
    TD_REPLY(p, rq, stream_data_readiness_response, STREAM_DATA_READINESS_RESPONSE, .freestyle_libre2_readiness_id = 0);
}

/* ---- requests that are only acknowledged ------------------------------------------------------ */

/* faketandem does nothing for these but answer, with the cargo given here: a
 * status of 0 and, where the response has more, what faketandem puts in it.
 * Three it answers with no cargo at all. */
static const struct {
    td_msg_t request, response;
    uint8_t len;
    uint8_t cargo[5];
} acknowledged[] = {
    {TD_REMOTE_BG_ENTRY_REQUEST, TD_REMOTE_BG_ENTRY_RESPONSE, 1, {0}},
    {TD_REMOTE_CARB_ENTRY_REQUEST, TD_REMOTE_CARB_ENTRY_RESPONSE, 1, {0}},
    {TD_BOLUS_PERMISSION_RELEASE_REQUEST, TD_BOLUS_PERMISSION_RELEASE_RESPONSE, 1, {0}},
    {TD_PLAY_SOUND_REQUEST, TD_PLAY_SOUND_RESPONSE, 1, {0}},
    {TD_DISCONNECT_PUMP_REQUEST, TD_DISCONNECT_PUMP_RESPONSE, 1, {0}},
    {TD_USER_INTERACTION_REQUEST, TD_USER_INTERACTION_RESPONSE, 1, {0}},
    {TD_STREAM_DATA_PREFLIGHT_REQUEST, TD_STREAM_DATA_PREFLIGHT_RESPONSE, 3, {0}},
    {TD_PRIME_TUBING_SUSPEND_REQUEST, TD_PRIME_TUBING_SUSPEND_RESPONSE, 3, {0}},
    {TD_ADDITIONAL_BOLUS_REQUEST, TD_ADDITIONAL_BOLUS_RESPONSE, 5, {0, 1, 0, 0, 0}}, /* bolus id 1 */
    {TD_ACTIVATE_SHELF_MODE_REQUEST, TD_ACTIVATE_SHELF_MODE_RESPONSE, 0, {0}},
    {TD_FACTORY_RESET_REQUEST, TD_FACTORY_RESET_RESPONSE, 0, {0}},
    {TD_FACTORY_RESET_B_REQUEST, TD_FACTORY_RESET_B_RESPONSE, 0, {0}},
    {TD_SET_PUMP_ALERT_SNOOZE_REQUEST, TD_SET_PUMP_ALERT_SNOOZE_RESPONSE, 1, {0}},
    {TD_SET_AUTO_OFF_ALERT_REQUEST, TD_SET_AUTO_OFF_ALERT_RESPONSE, 1, {0}},
    {TD_SET_BG_REMINDER_REQUEST, TD_SET_BG_REMINDER_RESPONSE, 1, {0}},
    {TD_SET_SITE_CHANGE_REMINDER_REQUEST, TD_SET_SITE_CHANGE_REMINDER_RESPONSE, 1, {0}},
    {TD_SET_MISSED_MEAL_BOLUS_REMINDER_REQUEST, TD_SET_MISSED_MEAL_BOLUS_REMINDER_RESPONSE, 1, {0}},
    {TD_SET_LOW_INSULIN_ALERT_REQUEST, TD_SET_LOW_INSULIN_ALERT_RESPONSE, 1, {0}},
    {TD_SET_IDP_SETTINGS_REQUEST, TD_SET_IDP_SETTINGS_RESPONSE, 2, {0, 2}},
    {TD_SET_ACTIVE_IDP_REQUEST, TD_SET_ACTIVE_IDP_RESPONSE, 1, {0}},
    {TD_DELETE_IDP_REQUEST, TD_DELETE_IDP_RESPONSE, 2, {0}},
    {TD_RENAME_IDP_REQUEST, TD_RENAME_IDP_RESPONSE, 2, {0, 1}}, /* one profile */
    {TD_SET_DEXCOM_G7_PAIRING_CODE_REQUEST, TD_SET_DEXCOM_G7_PAIRING_CODE_RESPONSE, 2, {0}},
    {TD_SET_G6_TRANSMITTER_ID_REQUEST, TD_SET_G6_TRANSMITTER_ID_RESPONSE, 1, {0}},
    {TD_START_DEXCOM_G6_SENSOR_SESSION_REQUEST, TD_START_DEXCOM_G6_SENSOR_SESSION_RESPONSE, 1, {0}},
    {TD_STOP_DEXCOM_CGM_SENSOR_SESSION_REQUEST, TD_STOP_DEXCOM_CGM_SENSOR_SESSION_RESPONSE, 1, {0}},
    {TD_CGM_HIGH_LOW_ALERT_REQUEST, TD_CGM_HIGH_LOW_ALERT_RESPONSE, 1, {0}},
    {TD_CGM_RISE_FALL_ALERT_REQUEST, TD_CGM_RISE_FALL_ALERT_RESPONSE, 1, {0}},
    {TD_CGM_OUT_OF_RANGE_ALERT_REQUEST, TD_CGM_OUT_OF_RANGE_ALERT_RESPONSE, 1, {0}},
};

static void acknowledge(tandem_t *p, const td_request_t *rq)
{
    for (size_t i = 0; i < sizeof acknowledged / sizeof acknowledged[0]; i++) {
        if (acknowledged[i].request == rq->id) {
            td_reply(p, rq, acknowledged[i].response, acknowledged[i].cargo, acknowledged[i].len);
            return;
        }
    }
}

const td_handler_t td_handlers_control[] = {
    {TD_BOLUS_PERMISSION_REQUEST, true, bolus_permission},
    {TD_BOLUS_CALC_DATA_SNAPSHOT_REQUEST, true, bolus_calc_data_snapshot},
    {TD_INITIATE_BOLUS_REQUEST, true, initiate_bolus},
    {TD_CANCEL_BOLUS_REQUEST, true, cancel_bolus},
    {TD_SET_TEMP_RATE_REQUEST, true, set_temp_rate},
    {TD_STOP_TEMP_RATE_REQUEST, true, stop_temp_rate},
    {TD_SUSPEND_PUMPING_REQUEST, true, suspend_pumping},
    {TD_RESUME_PUMPING_REQUEST, true, resume_pumping},
    {TD_CHANGE_TIME_DATE_REQUEST, true, change_time_date},
    {TD_DISMISS_NOTIFICATION_REQUEST, true, dismiss_notification},
    {TD_SET_SENSOR_TYPE_REQUEST, true, set_sensor_type},
    {TD_STREAM_DATA_READINESS_REQUEST, true, stream_data_readiness},
    {TD_REMOTE_BG_ENTRY_REQUEST, true, acknowledge},
    {TD_REMOTE_CARB_ENTRY_REQUEST, true, acknowledge},
    {TD_BOLUS_PERMISSION_RELEASE_REQUEST, true, acknowledge},
    {TD_PLAY_SOUND_REQUEST, true, acknowledge},
    {TD_DISCONNECT_PUMP_REQUEST, true, acknowledge},
    {TD_USER_INTERACTION_REQUEST, true, acknowledge},
    {TD_STREAM_DATA_PREFLIGHT_REQUEST, true, acknowledge},
    {TD_PRIME_TUBING_SUSPEND_REQUEST, true, acknowledge},
    {TD_ADDITIONAL_BOLUS_REQUEST, true, acknowledge},
    {TD_ACTIVATE_SHELF_MODE_REQUEST, true, acknowledge},
    {TD_FACTORY_RESET_REQUEST, true, acknowledge},
    {TD_FACTORY_RESET_B_REQUEST, true, acknowledge},
    {TD_SET_PUMP_ALERT_SNOOZE_REQUEST, true, acknowledge},
    {TD_SET_AUTO_OFF_ALERT_REQUEST, true, acknowledge},
    {TD_SET_BG_REMINDER_REQUEST, true, acknowledge},
    {TD_SET_SITE_CHANGE_REMINDER_REQUEST, true, acknowledge},
    {TD_SET_MISSED_MEAL_BOLUS_REMINDER_REQUEST, true, acknowledge},
    {TD_SET_LOW_INSULIN_ALERT_REQUEST, true, acknowledge},
    {TD_SET_IDP_SETTINGS_REQUEST, true, acknowledge},
    {TD_SET_ACTIVE_IDP_REQUEST, true, acknowledge},
    {TD_DELETE_IDP_REQUEST, true, acknowledge},
    {TD_RENAME_IDP_REQUEST, true, acknowledge},
    {TD_SET_DEXCOM_G7_PAIRING_CODE_REQUEST, true, acknowledge},
    {TD_SET_G6_TRANSMITTER_ID_REQUEST, true, acknowledge},
    {TD_START_DEXCOM_G6_SENSOR_SESSION_REQUEST, true, acknowledge},
    {TD_STOP_DEXCOM_CGM_SENSOR_SESSION_REQUEST, true, acknowledge},
    {TD_CGM_HIGH_LOW_ALERT_REQUEST, true, acknowledge},
    {TD_CGM_RISE_FALL_ALERT_REQUEST, true, acknowledge},
    {TD_CGM_OUT_OF_RANGE_ALERT_REQUEST, true, acknowledge},
    {TD_MSG_COUNT, false, NULL},
};
