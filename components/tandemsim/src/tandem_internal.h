/* Shared by the simulated Tandem pump's sources.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "tandem.h"

/* A request, once its fragments are together and its trailer dropped. */
typedef struct {
    td_chr_t chr;
    td_msg_t id;
    uint8_t tx_id;
    const uint8_t *cargo;
    size_t len;
} td_request_t;

typedef void (*td_handler_fn)(tandem_t *p, const td_request_t *rq);

typedef struct {
    td_msg_t request;
    bool needs_session; /* answered only once the phone has paired on this connection */
    td_handler_fn fn;
} td_handler_t;

/* Each source's handlers, ended by one with no fn. */
extern const td_handler_t td_handlers_core[];
extern const td_handler_t td_handlers_pairing[];
extern const td_handler_t td_handlers_status[];
extern const td_handler_t td_handlers_settings[];
extern const td_handler_t td_handlers_control[];
extern const td_handler_t td_handlers_history[];
extern const td_handler_t td_handlers_cartridge[];

/* A message to the phone, on its own characteristic, signed if it is one of
 * the signed ones. */
void td_send(tandem_t *p, td_msg_t msg, uint8_t tx_id, const uint8_t *cargo, size_t n);
/* The answer to a request, under its transaction id. */
static inline void td_reply(tandem_t *p, const td_request_t *rq, td_msg_t response, const uint8_t *cargo, size_t n)
{
    td_send(p, response, rq->tx_id, cargo, n);
}

/* Builds a response from its fields and sends it:
 *   TD_REPLY(p, rq, api_version_response, API_VERSION_RESPONSE, .major_version = 3); */
#define TD_REPLY(p, rq, snake, UPPER, ...)                             \
    do {                                                               \
        td_##snake##_t td_m_ = {__VA_ARGS__};                          \
        uint8_t td_c_[TD_SIZE_##UPPER];                                \
        td_reply(p, rq, TD_##UPPER, td_c_, td_##snake##_encode(&td_m_, td_c_)); \
    } while (0)

void td_log(tandem_t *p, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void td_drop_link(tandem_t *p, const char *why);
void td_pairing_reset(tandem_t *p);

/* ---- state.c ---------------------------------------------------------------------- */

#define TD_BASAL_CYCLE_MS (5 * 60 * 1000LL)

int64_t td_now(const tandem_t *p); /* Unix ms */
/* Milliseconds as seconds, in the floating point faketandem's durations give. */
double td_seconds(int64_t ms);
/* The pump's clock at a moment: seconds since 2008, and the minute of its day. */
uint32_t td_pump_time_at(const tandem_t *p, int64_t ms);
int td_pump_minute_at(const tandem_t *p, int64_t ms);
/* Something changed that is to be saved at the next tick. */
void td_changed(tandem_t *p);

double td_profile_rate(const tandem_t *p); /* units an hour */
double td_temp_rate(const tandem_t *p);
td_idp_profile_t *td_idp_find(tandem_t *p, int id);
int td_idp_segment_in_force(const td_idp_profile_t *idp, int minute);
/* Takes the basal rate of the first profile's segment in force at this minute. */
void td_idp_follow(tandem_t *p, int minute);

uint64_t td_note_bits(const tandem_t *p, td_note_t category);
bool td_note_highest(const tandem_t *p, td_alert_t *out);
bool td_note_raise(tandem_t *p, td_note_t category, uint8_t bit, uint32_t fault_id, td_alert_t *out);
void td_note_clear(tandem_t *p, td_note_t category, uint8_t bit);
uint32_t td_note_event(td_note_t category);

typedef struct {
    int type;                  /* 0: bolus insulin over the profile's duration; 1: Control-IQ's six hours */
    double mudaliar;           /* bolus insulin still acting */
    double mudaliar_total;     /* what those boluses were */
    int64_t time_remaining_ms; /* until the last of them has acted */
    double swan6hr;            /* boluses and basal off the profile, over six hours */
} td_iob_t;
td_iob_t td_iob_read(const tandem_t *p);
double td_iob_displayed(const tandem_t *p);
void td_iob_record_bolus(tandem_t *p);
void td_iob_record_deviation(tandem_t *p, int64_t at_ms, double units);

/* ---- delivery.c --------------------------------------------------------------------- */

/* What the phone is told changed, on the QUALIFYING_EVENTS characteristic. */
#define TD_QE_ALERT 1u
#define TD_QE_ALARM 2u
#define TD_QE_REMINDER 4u
#define TD_QE_MALFUNCTION 8u
#define TD_QE_CGM_ALERT 16u
#define TD_QE_PUMP_SUSPEND 64u
#define TD_QE_PUMP_RESUME 128u
#define TD_QE_BASAL_CHANGE 512u
#define TD_QE_BOLUS_CHANGE 1024u
#define TD_QE_BATTERY 65536u
#define TD_QE_REMAINING_INSULIN 262144u
void td_qualifying_event(tandem_t *p, uint32_t bits);

#define TD_BOLUS_SOURCE_BLUETOOTH 8
/* Why a bolus ended, as LastBolusStatus and BolusCompleted give it. */
#define TD_BOLUS_STOPPED 0
#define TD_BOLUS_COMPLETED 3

void td_delivery_init(tandem_t *p);
void td_bolus_start(tandem_t *p, uint32_t bolus_id, uint32_t milliunits, int8_t type_bitmask);
bool td_bolus_stop(tandem_t *p);
void td_temp_rate_set(tandem_t *p, uint8_t percent, int minutes, uint16_t temp_rate_id);
void td_temp_rate_stop(tandem_t *p);
bool td_temp_rate_end(tandem_t *p, int64_t at_ms);
void td_suspend(tandem_t *p);
void td_resume(tandem_t *p);
void td_closed_loop_set(tandem_t *p, bool on);
/* The basal cycle, if it is on, up to now. */
void td_cycle_advance(tandem_t *p);

/* ---- history.c ---------------------------------------------------------------------- */

void td_history_bolus_activated(tandem_t *p, uint32_t bolus_id, double units);
void td_history_bolus_completed(tandem_t *p, uint32_t bolus_id, double delivered, double requested, int end_reason);
void td_history_temp_rate_activated(tandem_t *p);
void td_history_temp_rate_completed(tandem_t *p, uint16_t temp_rate_id, int64_t end_ms, int64_t at_ms);
void td_history_set_temp_rate_response(tandem_t *p, uint16_t temp_rate_id);
void td_history_suspended(tandem_t *p);
void td_history_resumed(tandem_t *p);
void td_history_note_activated(tandem_t *p, const td_alert_t *a, int64_t at_ms);
void td_history_note_cleared(tandem_t *p, const td_alert_t *a, int64_t at_ms);
void td_history_clock_set(tandem_t *p, uint32_t prior, uint32_t after);
void td_history_basal_delivery(tandem_t *p, int64_t at_ms, int source, int rate, int profile_rate, int algorithm_rate,
                               int temp_rate);
void td_history_daily_basal(tandem_t *p, int64_t at_ms, double daily_total, double last_rate);
void td_history_pcm_change(tandem_t *p, int64_t at_ms, int pcm, int previous, bool suspended, bool closed_loop);
void td_history_cartridge_filled(tandem_t *p, double units);
void td_history_tubing_filled(tandem_t *p, double units);
void td_history_cannula_filled(tandem_t *p, double units);

/* ---- cartridge.c -------------------------------------------------------------------- */

void td_cartridge_tick(tandem_t *p);
/* A response with a status alone, signed or not as its message is. */
void td_reply_status(tandem_t *p, const td_request_t *rq, td_msg_t response, uint8_t status);
/* The answer to a request the pump refuses: its opcode and a code, on CURRENT_STATUS. */
void td_reply_error(tandem_t *p, const td_request_t *rq, uint8_t code);
/* pumpX2's ErrorResponse code for a signed request that does not verify. */
#define TD_ERROR_INVALID_AUTHENTICATION 9
