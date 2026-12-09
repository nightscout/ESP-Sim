/*
 * The simulated Tandem pump's status reads: what an app polls and what it
 * asks after a qualifying event. Follows faketandem's pkg/handler:
 * generic_settings.go with the cargo of pkg/settings/defaults.go,
 * dynamic_status.go, state_status.go, notification_status.go,
 * alarm_status.go, limits.go and the reads of idp.go and cartridge.go.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <math.h>
#include <string.h>

#include "tandem_internal.h"

/* ---- answers that never change -------------------------------------------------------- */

/* A response whose every field is zero. */
static void reply_zeros(tandem_t *p, const td_request_t *rq, td_msg_t response)
{
    uint8_t cargo[32] = {0};
    td_reply(p, rq, response, cargo, td_msg_table[response].size);
}

#define FIXED(fn, snake, UPPER, ...)                           \
    static void fn(tandem_t *p, const td_request_t *rq)        \
    {                                                          \
        TD_REPLY(p, rq, snake, UPPER, __VA_ARGS__);            \
    }

#define ZEROS(fn, UPPER)                                       \
    static void fn(tandem_t *p, const td_request_t *rq)        \
    {                                                          \
        reply_zeros(p, rq, TD_##UPPER);                        \
    }

FIXED(basal_iq_settings, basal_iq_settings_response, BASAL_IQ_SETTINGS_RESPONSE, .hypo_minimization = 1,
      .suspend_alert = 1, .resume_alert = 1)
FIXED(basal_iq_status, basal_iq_status_response, BASAL_IQ_STATUS_RESPONSE, .delivering_therapy = true)
ZEROS(basal_iq_alert_info, BASAL_IQ_ALERT_INFO_RESPONSE)
FIXED(current_egv, current_egv_gui_data_response, CURRENT_EGV_GUI_DATA_RESPONSE, .cgm_reading = 120)
FIXED(current_egv_v2, current_egv_gui_data_v2_response, CURRENT_EGV_GUI_DATA_V2_RESPONSE, .cgm_reading = 120)
FIXED(home_screen_mirror, home_screen_mirror_response, HOME_SCREEN_MIRROR_RESPONSE, .cgm_display_data = true)
FIXED(cgm_status, cgm_status_response, CGM_STATUS_RESPONSE, .session_state_id = 1, .transmitter_battery_status_id = 1)
FIXED(cgm_status_v2, cgm_status_v2_response, CGM_STATUS_V2_RESPONSE, .session_state_id = 2,
      .transmitter_battery_status_id = 3, .cgm_sensor_type_id = 1)
FIXED(cgm_hardware_info, cgm_hardware_info_response, CGM_HARDWARE_INFO_RESPONSE, .hardware_info_string = "80AB12")
FIXED(cgm_glucose_alert_settings, cgm_glucose_alert_settings_response, CGM_GLUCOSE_ALERT_SETTINGS_RESPONSE,
      .high_glucose_alert_threshold = 250, .low_glucose_alert_threshold = 70)
ZEROS(cgm_oor_alert_settings, CGMOOR_ALERT_SETTINGS_RESPONSE)
ZEROS(cgm_rate_alert_settings, CGM_RATE_ALERT_SETTINGS_RESPONSE)
FIXED(cgm_support_package_status, cgm_support_package_status_response, CGM_SUPPORT_PACKAGE_STATUS_RESPONSE,
      .validity = true)
ZEROS(saved_g7_pairing_code, GET_SAVED_G7_PAIRING_CODE_RESPONSE)
ZEROS(extended_bolus_status, EXTENDED_BOLUS_STATUS_RESPONSE)
ZEROS(extended_bolus_status_v2, EXTENDED_BOLUS_STATUS_V2_RESPONSE)
FIXED(bolus_permission_change_reason, bolus_permission_change_reason_response,
      BOLUS_PERMISSION_CHANGE_REASON_RESPONSE, .is_acked = true, .current_permission_holder = true)
FIXED(localization, localization_response, LOCALIZATION_RESPONSE, .languages_available_bitmask = 1)
FIXED(pump_settings, pump_settings_response, PUMP_SETTINGS_RESPONSE, .low_insulin_threshold = 20)
ZEROS(send_tips_control_generic_test, SEND_TIPS_CONTROL_GENERIC_TEST_RESPONSE)
FIXED(pump_features_v1, pump_features_v1_response, PUMP_FEATURES_V1_RESPONSE, .int_map = 0x0405)
ZEROS(pump_features_v2, PUMP_FEATURES_V2_RESPONSE)
/* A Mobi's, as pumpX2's own tests have one. */
FIXED(pump_version, pump_version_response, PUMP_VERSION_RESPONSE, .arm_sw_ver = 3628697757u, .serial_num = 1226976,
      .part_num = 1013045, .pump_rev = "0", .pcba_sn = 232700077, .pcba_rev = "0", .model_num = 1004000)
FIXED(pump_version_b, pump_version_b_response, PUMP_VERSION_B_RESPONSE, .software_name = "1.1.1",
      .serial_number = 123456, .model_number = 1000, .pump_revision = "A", .pcb_revision_number_a = "A")
FIXED(ble_software_info, ble_software_info_response, BLE_SOFTWARE_INFO_RESPONSE, .soft_device_major_version = 1)
ZEROS(temp_rate_status, TEMP_RATE_STATUS_RESPONSE)

/* faketandem cannot build these two (their fields are records of their own),
 * and answers with no cargo. */
static void reminders(tandem_t *p, const td_request_t *rq)
{
    td_reply(p, rq, TD_REMINDERS_RESPONSE, NULL, 0);
}

static void control_iq_sleep_schedule(tandem_t *p, const td_request_t *rq)
{
    /* Nor, once a schedule was written, any answer at all: what was written
     * does not fit the response. */
    if (!p->st.sleep_schedule_written) {
        td_reply(p, rq, TD_CONTROL_IQ_SLEEP_SCHEDULE_RESPONSE, NULL, 0);
    }
}

/* faketandem cannot build a LastBGResponse either (it takes a source it has
 * no way to name), and does not answer. */
static void last_bg(tandem_t *p, const td_request_t *rq)
{
    td_log(p, "%s: not answered", td_msg_table[rq->id].name);
}

/* Two version strings of 18 and 17 bytes, each before three zero numbers:
 * the form of this response that is a byte short of its size. */
static void common_software_info(tandem_t *p, const td_request_t *rq)
{
    uint8_t cargo[TD_SIZE_COMMON_SOFTWARE_INFO_RESPONSE - 1] = {0};
    td_put_text(cargo, "1.0.0.0", 18);
    td_put_text(cargo + 30, "1.0.0.0", 17);
    td_reply(p, rq, TD_COMMON_SOFTWARE_INFO_RESPONSE, cargo, sizeof cargo);
}

/* The first segment of the default profile, whatever the profiles hold now. */
static void current_active_idp_values(tandem_t *p, const td_request_t *rq)
{
    uint8_t cargo[TD_SIZE_CURRENT_ACTIVE_IDP_VALUES_RESPONSE] = {0};
    td_put_u32(cargo, 10000);   /* carb ratio */
    cargo[5] = 110;             /* target BG: one byte, after a zero */
    td_put_u16(cargo + 6, 300); /* insulin duration */
    td_put_u16(cargo + 8, 50);  /* ISF */
    td_reply(p, rq, TD_CURRENT_ACTIVE_IDP_VALUES_RESPONSE, cargo, sizeof cargo);
}

static void pump_globals(tandem_t *p, const td_request_t *rq)
{
    const tandem_state_t *st = &p->st;
    TD_REPLY(p, rq, pump_globals_response, PUMP_GLOBALS_RESPONSE, .quick_bolus_enabled_raw = st->quick_bolus_enabled,
             .quick_bolus_increment_units = st->quick_bolus_units, .quick_bolus_increment_carbs = st->quick_bolus_carbs,
             .quick_bolus_entry_type = st->quick_bolus_entry_type, .quick_bolus_annun = st->annun_quick_bolus,
             .bolus_annun = st->annun_bolus, .reminder_annun = st->annun_reminder, .alert_annun = st->annun_alert,
             .alarm_annun = st->annun_alarm);
}

/* ---- the body of the pump ------------------------------------------------------------- */

static void current_battery_v1(tandem_t *p, const td_request_t *rq)
{
    TD_REPLY(p, rq, current_battery_v1_response, CURRENT_BATTERY_V1_RESPONSE,
             .current_battery_abc = (int8_t)p->st.battery, .current_battery_ibc = (int8_t)p->st.battery);
}

static void current_battery_v2(tandem_t *p, const td_request_t *rq)
{
    TD_REPLY(p, rq, current_battery_v2_response, CURRENT_BATTERY_V2_RESPONSE,
             .current_battery_abc = (int8_t)p->st.battery, .current_battery_ibc = (int8_t)p->st.battery);
}

/* Whole units. */
static void insulin_status(tandem_t *p, const td_request_t *rq)
{
    TD_REPLY(p, rq, insulin_status_response, INSULIN_STATUS_RESPONSE,
             .current_insulin_amount = (uint16_t)(int)p->st.reservoir);
}

static uint32_t milliunits(double units)
{
    return (uint32_t)(int64_t)round(units * 1000);
}

static void control_iq_iob(tandem_t *p, const td_request_t *rq)
{
    td_iob_t iob = td_iob_read(p);
    TD_REPLY(p, rq, control_iqiob_response, CONTROL_IQIOB_RESPONSE, .mudaliar_iob = milliunits(iob.mudaliar),
             .time_remaining_seconds = (uint32_t)(iob.time_remaining_ms / 1000),
             .mudaliar_total_iob = milliunits(iob.mudaliar_total), .swan6hr_iob = milliunits(iob.swan6hr),
             .iob_type_id = (int8_t)iob.type);
}

static void non_control_iq_iob(tandem_t *p, const td_request_t *rq)
{
    td_iob_t iob = td_iob_read(p);
    TD_REPLY(p, rq, non_control_iqiob_response, NON_CONTROL_IQIOB_RESPONSE, .iob = milliunits(iob.mudaliar),
             .time_remaining = (uint32_t)(iob.time_remaining_ms / 1000), .total_iob = milliunits(iob.mudaliar_total));
}

/* ---- delivery ----------------------------------------------------------------------------- */

#define BASAL_MODIFIED_SUSPEND 0x01
#define BASAL_MODIFIED_TEMP_RATE 0x02

static void current_basal_status(tandem_t *p, const td_request_t *rq)
{
    double profile = td_profile_rate(p), current = profile;
    int8_t modified = 0;
    if (p->st.temp_active) {
        current = td_temp_rate(p);
        modified = BASAL_MODIFIED_TEMP_RATE;
    }
    if (p->st.suspended) {
        current = 0;
        modified = BASAL_MODIFIED_SUSPEND;
    }
    TD_REPLY(p, rq, current_basal_status_response, CURRENT_BASAL_STATUS_RESPONSE,
             .profile_basal_rate = (uint32_t)(int)(profile * 1000),
             .current_basal_rate = (uint32_t)(int)(current * 1000), .basal_modified_bitmask = modified);
}

static void current_bolus_status(tandem_t *p, const td_request_t *rq)
{
    const tandem_state_t *st = &p->st;
    if (!st->bolus_active) {
        TD_REPLY(p, rq, current_bolus_status_response, CURRENT_BOLUS_STATUS_RESPONSE, .timestamp = tandem_pump_time(p));
        return;
    }
    TD_REPLY(p, rq, current_bolus_status_response, CURRENT_BOLUS_STATUS_RESPONSE, .status_id = 1,
             .bolus_id = (uint16_t)st->bolus_id, .timestamp = td_pump_time_at(p, st->bolus_start_ms),
             .requested_volume = (uint32_t)(int)((double)st->bolus_total / 1000.0 * 1000),
             .bolus_source_id = (int8_t)st->bolus_source, .bolus_type_bitmask = st->bolus_type);
}

/* The last bolus that ended, finished or cut short. Before one has, zeros. */
typedef struct {
    uint32_t id, timestamp, delivered, requested, since_reset;
    uint8_t end_reason, source, type;
    bool valid;
} last_bolus_t;

static last_bolus_t last_bolus(const tandem_t *p)
{
    const tandem_state_t *st = &p->st;
    if (!st->last_bolus_valid) {
        return (last_bolus_t){0};
    }
    return (last_bolus_t){
        .id = st->last_bolus_id,
        .timestamp = td_pump_time_at(p, st->last_bolus_end_ms),
        .delivered = (uint32_t)(int64_t)(st->last_bolus_delivered * 1000),
        .requested = (uint32_t)(int64_t)((double)st->last_bolus_requested / 1000.0 * 1000),
        .since_reset = st->last_bolus_since_reset,
        .end_reason = st->last_bolus_end_reason,
        .source = st->last_bolus_source,
        .type = (uint8_t)st->last_bolus_type,
        .valid = true,
    };
}

static void last_bolus_status(tandem_t *p, const td_request_t *rq)
{
    last_bolus_t b = last_bolus(p);
    TD_REPLY(p, rq, last_bolus_status_response, LAST_BOLUS_STATUS_RESPONSE, .bolus_id = (uint16_t)b.id,
             .timestamp = b.timestamp, .delivered_volume = b.delivered, .bolus_status_id = (int8_t)b.end_reason,
             .bolus_source_id = (int8_t)b.source, .bolus_type_bitmask = (int8_t)b.type);
}

static void last_bolus_status_v2(tandem_t *p, const td_request_t *rq)
{
    last_bolus_t b = last_bolus(p);
    TD_REPLY(p, rq, last_bolus_status_v2_response, LAST_BOLUS_STATUS_V2_RESPONSE, .bolus_id = (uint16_t)b.id,
             .timestamp = b.timestamp, .delivered_volume = b.delivered, .bolus_status_id = (int8_t)b.end_reason,
             .bolus_source_id = (int8_t)b.source, .bolus_type_bitmask = (int8_t)b.type,
             .requested_volume = b.requested);
}

static void last_bolus_status_v3(tandem_t *p, const td_request_t *rq)
{
    last_bolus_t b = last_bolus(p);
    TD_REPLY(p, rq, last_bolus_status_v3_response, LAST_BOLUS_STATUS_V3_RESPONSE,
             .last_bolus_type_bitmask = b.valid ? 0x01 : 0, /* a standard bolus, no extended one */
             .standard_bolus_id = (uint16_t)b.id, .standard_bolus_timestamp = b.timestamp,
             .standard_bolus_delivered_volume = b.delivered, .standard_bolus_end_reason_id = b.end_reason,
             .standard_bolus_source_id = b.source, .standard_bolus_type_bitmask = b.type,
             .standard_bolus_requested_volume = b.requested, .standard_bolus_seconds_since_pump_reset = b.since_reset);
}

static void temp_rate(tandem_t *p, const td_request_t *rq)
{
    const tandem_state_t *st = &p->st;
    if (!st->temp_active) {
        reply_zeros(p, rq, TD_TEMP_RATE_RESPONSE);
        return;
    }
    bool timed = st->temp_start_ms && st->temp_end_ms;
    TD_REPLY(p, rq, temp_rate_response, TEMP_RATE_RESPONSE, .active = true, .percentage = st->temp_percent,
             .start_time_raw = td_pump_time_at(p, st->temp_start_ms),
             .duration = timed ? (uint32_t)(int64_t)td_seconds(st->temp_end_ms - st->temp_start_ms) : 0);
}

/* ---- Control-IQ, limits and profiles ------------------------------------------------------- */

static void control_iq_info_v1(tandem_t *p, const td_request_t *rq)
{
    const tandem_state_t *st = &p->st;
    TD_REPLY(p, rq, control_iq_info_v1_response, CONTROL_IQ_INFO_V1_RESPONSE, .closed_loop_enabled = st->closed_loop,
             .weight = st->weight, .total_daily_insulin = (int8_t)st->total_daily_insulin,
             .current_user_mode_type_id = st->control_iq_mode);
}

static void control_iq_info_v2(tandem_t *p, const td_request_t *rq)
{
    const tandem_state_t *st = &p->st;
    TD_REPLY(p, rq, control_iq_info_v2_response, CONTROL_IQ_INFO_V2_RESPONSE, .closed_loop_enabled = st->closed_loop,
             .weight = st->weight, .total_daily_insulin = (int8_t)st->total_daily_insulin,
             .current_user_mode_type_id = st->control_iq_mode);
}

static void global_max_bolus_settings(tandem_t *p, const td_request_t *rq)
{
    TD_REPLY(p, rq, global_max_bolus_settings_response, GLOBAL_MAX_BOLUS_SETTINGS_RESPONSE,
             .max_bolus = (uint16_t)p->st.max_bolus, .max_bolus_default = (uint16_t)p->st.max_bolus_default);
}

static void basal_limit_settings(tandem_t *p, const td_request_t *rq)
{
    TD_REPLY(p, rq, basal_limit_settings_response, BASAL_LIMIT_SETTINGS_RESPONSE, .basal_limit = p->st.max_basal,
             .basal_limit_default = p->st.max_basal_default);
}

static void profile_status(tandem_t *p, const td_request_t *rq)
{
    const tandem_state_t *st = &p->st;
    int8_t slot[TD_IDP_PROFILES_MAX];
    for (int i = 0; i < TD_IDP_PROFILES_MAX; i++) {
        slot[i] = i < st->n_profiles ? (int8_t)st->profiles[i].id : -1;
    }
    int active = st->n_profiles ? td_idp_segment_in_force(&st->profiles[0], td_pump_minute_at(p, td_now(p))) : 0;
    TD_REPLY(p, rq, profile_status_response, PROFILE_STATUS_RESPONSE, .number_of_profiles = (int8_t)st->n_profiles,
             .idp_slot0_id = slot[0], .idp_slot1_id = slot[1], .idp_slot2_id = slot[2], .idp_slot3_id = slot[3],
             .idp_slot4_id = slot[4], .idp_slot5_id = slot[5], .active_segment_index = (int8_t)active);
}

static void idp_settings(tandem_t *p, const td_request_t *rq)
{
    const td_idp_profile_t *idp = td_idp_find(p, rq->cargo[0]);
    if (!idp) {
        td_reply_error(p, rq, 0);
        return;
    }
    if (idp->name[TD_IDP_NAME - 1]) {
        td_log(p, "profile %d's name is a byte longer than IDPSettingsResponse has room for", idp->id);
        return;
    }
    td_idp_settings_response_t m = {.idpid = (int8_t)idp->id,
                                    .number_of_profile_segments = (int8_t)idp->n_segments,
                                    .insulin_duration = idp->insulin_duration,
                                    .max_bolus = idp->max_bolus,
                                    .carb_entry = idp->carb_entry};
    memcpy(m.name, idp->name, TD_IDP_NAME - 1);
    uint8_t cargo[TD_SIZE_IDP_SETTINGS_RESPONSE];
    td_reply(p, rq, TD_IDP_SETTINGS_RESPONSE, cargo, td_idp_settings_response_encode(&m, cargo));
}

#define IDP_STATUS_ALL_FIELDS 31

static void idp_segment(tandem_t *p, const td_request_t *rq)
{
    const td_idp_profile_t *idp = td_idp_find(p, rq->cargo[0]);
    uint8_t index = rq->cargo[1];
    if (!idp || index >= idp->n_segments) {
        td_reply_error(p, rq, 0);
        return;
    }
    const td_idp_segment_t *s = &idp->segments[index];
    TD_REPLY(p, rq, idp_segment_response, IDP_SEGMENT_RESPONSE, .idpid = (int8_t)idp->id,
             .segment_index = (int8_t)index, .profile_start_time = s->start_minute, .profile_basal_rate = s->basal_rate,
             .profile_carb_ratio = s->carb_ratio, .profile_target_bg = s->target_bg, .profile_isf = s->isf,
             .idp_status_id = IDP_STATUS_ALL_FIELDS);
}

/* ---- alerts, alarms and the rest ----------------------------------------------------------- */

static void reply_bits(tandem_t *p, const td_request_t *rq, td_msg_t response, td_note_t category)
{
    uint8_t cargo[8];
    td_put_u64(cargo, td_note_bits(p, category));
    td_reply(p, rq, response, cargo, sizeof cargo);
}

static void alert_status(tandem_t *p, const td_request_t *rq)
{
    reply_bits(p, rq, TD_ALERT_STATUS_RESPONSE, TD_NOTE_ALERT);
}

static void alarm_status(tandem_t *p, const td_request_t *rq)
{
    reply_bits(p, rq, TD_ALARM_STATUS_RESPONSE, TD_NOTE_ALARM);
}

static void reminder_status(tandem_t *p, const td_request_t *rq)
{
    reply_bits(p, rq, TD_REMINDER_STATUS_RESPONSE, TD_NOTE_REMINDER);
}

static void cgm_alert_status(tandem_t *p, const td_request_t *rq)
{
    reply_bits(p, rq, TD_CGM_ALERT_STATUS_RESPONSE, TD_NOTE_CGM_ALERT);
}

static void malfunction_status(tandem_t *p, const td_request_t *rq)
{
    reply_bits(p, rq, TD_MALFUNCTION_BITMASK_STATUS_RESPONSE, TD_NOTE_MALFUNCTION);
}

/* The one the pump shows first: its bit, a malfunction's fault code, and
 * three bytes more. */
static void highest_aam(tandem_t *p, const td_request_t *rq)
{
    uint8_t cargo[TD_SIZE_HIGHEST_AAM_RESPONSE] = {0};
    td_alert_t a;
    if (td_note_highest(p, &a)) {
        td_put_u32(cargo, a.bit);
        td_put_u32(cargo + 4, a.fault_id);
    }
    td_reply(p, rq, TD_HIGHEST_AAM_RESPONSE, cargo, sizeof cargo);
}

#define AAM_TYPE_NONE 5

/* The bits of one kind, twice: the kind asked for (by its place in pumpX2's
 * AamType, which is td_note_t's less one), or failing that the kind of the
 * highest one standing. */
static void active_aam_bits(tandem_t *p, const td_request_t *rq)
{
    uint8_t cargo[TD_SIZE_ACTIVE_AAM_BITS_RESPONSE] = {0};
    td_note_t category = rq->cargo[0] < TD_NOTE_MALFUNCTION ? (td_note_t)(rq->cargo[0] + 1) : TD_NOTE_NONE;
    td_alert_t a;
    if (category == TD_NOTE_NONE && td_note_highest(p, &a)) {
        category = (td_note_t)a.category;
    }
    cargo[16] = AAM_TYPE_NONE;
    if (category != TD_NOTE_NONE) {
        uint64_t mask = td_note_bits(p, category);
        td_put_u64(cargo, mask);
        td_put_u64(cargo + 8, mask);
        cargo[16] = (uint8_t)(category - 1);
    }
    td_reply(p, rq, TD_ACTIVE_AAM_BITS_RESPONSE, cargo, sizeof cargo);
}

const td_handler_t td_handlers_status[] = {
    {TD_BASAL_IQ_SETTINGS_REQUEST, true, basal_iq_settings},
    {TD_BASAL_IQ_STATUS_REQUEST, true, basal_iq_status},
    {TD_BASAL_IQ_ALERT_INFO_REQUEST, true, basal_iq_alert_info},
    {TD_CURRENT_EGV_GUI_DATA_REQUEST, true, current_egv},
    {TD_CURRENT_EGV_GUI_DATA_V2_REQUEST, true, current_egv_v2},
    {TD_HOME_SCREEN_MIRROR_REQUEST, true, home_screen_mirror},
    {TD_CGM_STATUS_REQUEST, true, cgm_status},
    {TD_CGM_STATUS_V2_REQUEST, true, cgm_status_v2},
    {TD_CGM_HARDWARE_INFO_REQUEST, true, cgm_hardware_info},
    {TD_CGM_GLUCOSE_ALERT_SETTINGS_REQUEST, true, cgm_glucose_alert_settings},
    {TD_CGMOOR_ALERT_SETTINGS_REQUEST, true, cgm_oor_alert_settings},
    {TD_CGM_RATE_ALERT_SETTINGS_REQUEST, true, cgm_rate_alert_settings},
    {TD_CGM_SUPPORT_PACKAGE_STATUS_REQUEST, true, cgm_support_package_status},
    {TD_GET_SAVED_G7_PAIRING_CODE_REQUEST, true, saved_g7_pairing_code},
    {TD_EXTENDED_BOLUS_STATUS_REQUEST, true, extended_bolus_status},
    {TD_EXTENDED_BOLUS_STATUS_V2_REQUEST, true, extended_bolus_status_v2},
    {TD_BOLUS_PERMISSION_CHANGE_REASON_REQUEST, true, bolus_permission_change_reason},
    {TD_LOCALIZATION_REQUEST, true, localization},
    {TD_PUMP_SETTINGS_REQUEST, true, pump_settings},
    {TD_SEND_TIPS_CONTROL_GENERIC_TEST_REQUEST, true, send_tips_control_generic_test},
    {TD_PUMP_FEATURES_V1_REQUEST, true, pump_features_v1},
    {TD_PUMP_FEATURES_V2_REQUEST, true, pump_features_v2},
    {TD_PUMP_VERSION_REQUEST, false, pump_version},
    {TD_PUMP_VERSION_B_REQUEST, false, pump_version_b},
    {TD_BLE_SOFTWARE_INFO_REQUEST, false, ble_software_info},
    {TD_COMMON_SOFTWARE_INFO_REQUEST, false, common_software_info},
    {TD_TEMP_RATE_STATUS_REQUEST, true, temp_rate_status},
    {TD_REMINDERS_REQUEST, true, reminders},
    {TD_LAST_BG_REQUEST, true, last_bg},
    {TD_CONTROL_IQ_SLEEP_SCHEDULE_REQUEST, true, control_iq_sleep_schedule},
    {TD_CURRENT_ACTIVE_IDP_VALUES_REQUEST, true, current_active_idp_values},
    {TD_PUMP_GLOBALS_REQUEST, true, pump_globals},
    {TD_CURRENT_BATTERY_V1_REQUEST, true, current_battery_v1},
    {TD_CURRENT_BATTERY_V2_REQUEST, true, current_battery_v2},
    {TD_INSULIN_STATUS_REQUEST, true, insulin_status},
    {TD_CONTROL_IQIOB_REQUEST, true, control_iq_iob},
    {TD_NON_CONTROL_IQIOB_REQUEST, true, non_control_iq_iob},
    {TD_CURRENT_BASAL_STATUS_REQUEST, true, current_basal_status},
    {TD_CURRENT_BOLUS_STATUS_REQUEST, true, current_bolus_status},
    {TD_LAST_BOLUS_STATUS_REQUEST, true, last_bolus_status},
    {TD_LAST_BOLUS_STATUS_V2_REQUEST, true, last_bolus_status_v2},
    {TD_LAST_BOLUS_STATUS_V3_REQUEST, true, last_bolus_status_v3},
    {TD_TEMP_RATE_REQUEST, true, temp_rate},
    {TD_CONTROL_IQ_INFO_V1_REQUEST, true, control_iq_info_v1},
    {TD_CONTROL_IQ_INFO_V2_REQUEST, true, control_iq_info_v2},
    {TD_GLOBAL_MAX_BOLUS_SETTINGS_REQUEST, true, global_max_bolus_settings},
    {TD_BASAL_LIMIT_SETTINGS_REQUEST, true, basal_limit_settings},
    {TD_PROFILE_STATUS_REQUEST, true, profile_status},
    {TD_IDP_SETTINGS_REQUEST, true, idp_settings},
    {TD_IDP_SEGMENT_REQUEST, true, idp_segment},
    {TD_ALERT_STATUS_REQUEST, true, alert_status},
    {TD_ALARM_STATUS_REQUEST, true, alarm_status},
    {TD_REMINDER_STATUS_REQUEST, true, reminder_status},
    {TD_CGM_ALERT_STATUS_REQUEST, true, cgm_alert_status},
    {TD_MALFUNCTION_STATUS_REQUEST, true, malfunction_status},
    {TD_HIGHEST_AAM_REQUEST, true, highest_aam},
    {TD_ACTIVE_AAM_BITS_REQUEST, true, active_aam_bits},
    {TD_MSG_COUNT, false, NULL},
};
