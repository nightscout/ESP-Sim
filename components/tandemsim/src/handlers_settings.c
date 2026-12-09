/*
 * The simulated Tandem pump's settings writes: delivery limits, Control-IQ,
 * the quick bolus button and the pump's sounds, and the insulin delivery
 * profiles. Follows faketandem's pkg/handler: limits.go, settings_write.go
 * and the writes of idp.go, with pkg/state/idp.go.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <string.h>

#include "tandem_internal.h"

/* ---- limits ------------------------------------------------------------------------------ */

static void set_max_bolus_limit(tandem_t *p, const td_request_t *rq)
{
    p->st.max_bolus = td_u16(rq->cargo);
    td_changed(p);
    td_reply_status(p, rq, TD_SET_MAX_BOLUS_LIMIT_RESPONSE, 0);
}

static void set_max_basal_limit(tandem_t *p, const td_request_t *rq)
{
    p->st.max_basal = td_u32(rq->cargo);
    td_changed(p);
    td_reply_status(p, rq, TD_SET_MAX_BASAL_LIMIT_RESPONSE, 0);
}

/* ---- Control-IQ ---------------------------------------------------------------------------- */

static void set_modes(tandem_t *p, const td_request_t *rq)
{
    p->st.control_iq_mode = (int8_t)rq->cargo[0];
    td_changed(p);
    td_reply_status(p, rq, TD_SET_MODES_RESPONSE, 0);
}

/* On or off. The weight and total daily insulin that come with it are not taken. */
static void change_control_iq_settings(tandem_t *p, const td_request_t *rq)
{
    td_closed_loop_set(p, rq->cargo[0] == 1);
    uint8_t cargo[TD_SIZE_CHANGE_CONTROL_IQ_SETTINGS_RESPONSE] = {0};
    td_reply(p, rq, TD_CHANGE_CONTROL_IQ_SETTINGS_RESPONSE, cargo, sizeof cargo);
}

static void set_sleep_schedule(tandem_t *p, const td_request_t *rq)
{
    p->st.sleep_schedule_written = true;
    td_changed(p);
    td_reply_status(p, rq, TD_SET_SLEEP_SCHEDULE_RESPONSE, 0);
}

/* ---- the quick bolus button and the pump's sounds: read back in PumpGlobals -------------- */

/* SetQuickBolusSettingsRequest: enabled, mode, the increment in milliunits
 * and in milligrams of carbs, and which of them this write changes. */
static void set_quick_bolus_settings(tandem_t *p, const td_request_t *rq)
{
    const uint8_t *c = rq->cargo;
    uint8_t changed = c[6];
    if (changed & 0x01) {
        p->st.quick_bolus_enabled = (int8_t)c[0];
    }
    if (changed & 0x02) {
        p->st.quick_bolus_entry_type = (int8_t)c[1];
    }
    if (changed & 0x04) {
        p->st.quick_bolus_units = td_u16(c + 2);
    }
    if (changed & 0x08) {
        p->st.quick_bolus_carbs = td_u16(c + 4);
    }
    td_changed(p);
    td_reply_status(p, rq, TD_SET_QUICK_BOLUS_SETTINGS_RESPONSE, 0);
}

/* SetPumpSoundsRequest: a volume for each kind of sound, and in its last
 * byte which of them this write changes. */
static void set_pump_sounds(tandem_t *p, const td_request_t *rq)
{
    const uint8_t *c = rq->cargo;
    int8_t *const sounds[] = {NULL, &p->st.annun_quick_bolus, &p->st.annun_bolus, &p->st.annun_reminder,
                              &p->st.annun_alert, &p->st.annun_alarm};
    for (int i = 1; i <= 5; i++) {
        if (c[8] & (1 << i)) {
            *sounds[i] = (int8_t)c[i];
        }
    }
    td_changed(p);
    td_reply_status(p, rq, TD_SET_PUMP_SOUNDS_RESPONSE, 0);
}

/* ---- insulin delivery profiles ----------------------------------------------------------- */

#define IDP_OK 0
#define IDP_REJECTED 1

static int pump_minute(const tandem_t *p)
{
    return td_pump_minute_at(p, td_now(p));
}

/* A new profile: a copy of another's segments and settings, or one segment
 * from midnight. */
static void create_idp(tandem_t *p, const td_request_t *rq)
{
    td_create_idp_request_t m;
    if (!td_create_idp_request_parse(rq->cargo, rq->len, &m)) {
        return;
    }
    tandem_state_t *st = &p->st;
    td_cycle_advance(p);
    if (st->n_profiles == TD_IDP_PROFILES_MAX) {
        TD_REPLY(p, rq, create_idp_response, CREATE_IDP_RESPONSE, .status = IDP_REJECTED);
        return;
    }
    int id = 1;
    for (int i = 0; i < st->n_profiles; i++) {
        if (st->profiles[i].id >= id) {
            id = st->profiles[i].id + 1;
        }
    }
    const td_idp_profile_t *source = rq->cargo[33] == 0xff ? NULL : td_idp_find(p, rq->cargo[33]);
    td_idp_profile_t *idp = &st->profiles[st->n_profiles];
    if (source) {
        *idp = *source;
    } else {
        memset(idp, 0, sizeof *idp);
        idp->insulin_duration = m.profile_insulin_duration;
        idp->max_bolus = 25000;
        idp->carb_entry = rq->cargo[34] != 0;
        idp->n_segments = 1;
        idp->segments[0] = (td_idp_segment_t){.basal_rate = m.first_segment_profile_basal_rate,
                                              .carb_ratio = (uint32_t)m.first_segment_profile_carb_ratio,
                                              .target_bg = m.first_segment_profile_target_bg,
                                              .isf = m.first_segment_profile_isf};
    }
    idp->id = (uint8_t)id;
    memset(idp->name, 0, sizeof idp->name);
    memcpy(idp->name, rq->cargo, TD_IDP_NAME);
    st->n_profiles++;
    td_idp_follow(p, pump_minute(p));
    td_changed(p);
    TD_REPLY(p, rq, create_idp_response, CREATE_IDP_RESPONSE, .status = IDP_OK, .new_idpid = (int8_t)id);
}

enum { SEGMENT_MODIFY, SEGMENT_CREATE, SEGMENT_DELETE };

/* No two segments of a profile start at the same minute. */
static bool collides(const td_idp_profile_t *idp, uint16_t start_minute, int except)
{
    for (int i = 0; i < idp->n_segments; i++) {
        if (i != except && idp->segments[i].start_minute == start_minute) {
            return true;
        }
    }
    return false;
}

static int apply_segment(td_idp_profile_t *idp, int operation, int index, const td_idp_segment_t *segment)
{
    switch (operation) {
    case SEGMENT_MODIFY:
        /* The first segment stays at midnight. */
        if (index >= idp->n_segments || collides(idp, segment->start_minute, index) ||
            (index == 0 && segment->start_minute != 0)) {
            return IDP_REJECTED;
        }
        idp->segments[index] = *segment;
        return IDP_OK;
    case SEGMENT_CREATE:
        if (idp->n_segments == TD_IDP_SEGMENTS_MAX || collides(idp, segment->start_minute, -1)) {
            return IDP_REJECTED;
        }
        idp->segments[idp->n_segments++] = *segment;
        return IDP_OK;
    case SEGMENT_DELETE:
        if (index == 0 || index >= idp->n_segments) {
            return IDP_REJECTED;
        }
        memmove(&idp->segments[index], &idp->segments[index + 1],
                (size_t)(idp->n_segments - index - 1) * sizeof idp->segments[0]);
        idp->n_segments--;
        return IDP_OK;
    default:
        return IDP_REJECTED;
    }
}

/* One segment of a profile changed, added or deleted. A change to the first
 * profile is in force at once. */
static void set_idp_segment(tandem_t *p, const td_request_t *rq)
{
    td_set_idp_segment_request_t m;
    if (!td_set_idp_segment_request_parse(rq->cargo, rq->len, &m)) {
        return;
    }
    td_cycle_advance(p);
    td_idp_profile_t *idp = td_idp_find(p, rq->cargo[0]);
    td_idp_segment_t segment = {.start_minute = m.profile_start_time,
                                .basal_rate = m.profile_basal_rate,
                                .carb_ratio = m.profile_carb_ratio,
                                .target_bg = m.profile_target_bg,
                                .isf = m.profile_isf};
    int status = idp ? apply_segment(idp, rq->cargo[3], rq->cargo[2], &segment) : IDP_REJECTED;
    if (status == IDP_OK) {
        if (idp == &p->st.profiles[0]) {
            td_idp_follow(p, pump_minute(p));
        }
        td_changed(p);
    }
    TD_REPLY(p, rq, set_idp_segment_response, SET_IDP_SEGMENT_RESPONSE, .status = (int8_t)status);
}

const td_handler_t td_handlers_settings[] = {
    {TD_SET_MAX_BOLUS_LIMIT_REQUEST, true, set_max_bolus_limit},
    {TD_SET_MAX_BASAL_LIMIT_REQUEST, true, set_max_basal_limit},
    {TD_SET_MODES_REQUEST, true, set_modes},
    {TD_CHANGE_CONTROL_IQ_SETTINGS_REQUEST, true, change_control_iq_settings},
    {TD_SET_SLEEP_SCHEDULE_REQUEST, true, set_sleep_schedule},
    {TD_SET_QUICK_BOLUS_SETTINGS_REQUEST, true, set_quick_bolus_settings},
    {TD_SET_PUMP_SOUNDS_REQUEST, true, set_pump_sounds},
    {TD_CREATE_IDP_REQUEST, true, create_idp},
    {TD_SET_IDP_SEGMENT_REQUEST, true, set_idp_segment},
    {TD_MSG_COUNT, false, NULL},
};
