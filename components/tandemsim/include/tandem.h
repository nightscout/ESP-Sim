/*
 * A simulated Tandem insulin pump (t:slim X2 / Mobi), as its apps talk to
 * one: pumpX2 (controlX2) and TandemKit (Loop, Trio). It follows faketandem
 * (github.com/jwoglom/faketandem), the Go emulator: the same messages, in a
 * codec generated from faketandem's own (tandem_msgs.h), the same framing and
 * pairing, and the pump behind them rewritten in C.
 *
 * TEST EQUIPMENT ONLY: it delivers nothing; its reservoir, history and
 * readings are made up. Its pairing code and keys are its own.
 *
 * Portable C: the platform supplies a tandem_io_t and the crypto in
 * tandem_crypto.h.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "tandem_crypto.h"
#include "tandem_frame.h"
#include "tandem_msgs.h"

/* ---- GATT ------------------------------------------------------------------- */

/* The pump's service, 0xFDFB (Tandem's 16-bit UUID), and its characteristics,
 * indexed by td_chr_t. All are written and notified but HISTORY_LOG, which is
 * only notified. */
#define TD_SERVICE_UUID16 0xfdfb
const char *td_chr_uuid(td_chr_t chr);
bool td_chr_writable(td_chr_t chr);

/* What the pump's advertisement says of pairing, in the last byte of its
 * manufacturer data (company 0x059d): 00 01 1x. */
typedef enum {
    TD_NOT_DISCOVERABLE = 0, /* takes no connection */
    TD_DISCOVERABLE,         /* a paired phone may reconnect */
    TD_PAIR_STEP1,           /* showing its pairing code */
    TD_PAIR_STEP2,
} td_pairing_state_t;
void td_manufacturer_data(td_pairing_state_t state, uint8_t out[3]);

/* ---- state -------------------------------------------------------------------- */

#define TD_STATE_MAGIC 0x54444d31u /* "TDM1" */
#define TD_STATE_VERSION 2
#define TD_SERIAL_MAX 12
#define TD_KEY_MAX 64

/* Insulin delivery profiles (IDPs): up to six, each a day cut into up to 16
 * segments. The first is the one in force. */
#define TD_IDP_PROFILES_MAX 6
#define TD_IDP_SEGMENTS_MAX 16
#define TD_IDP_NAME 17

typedef struct {
    uint16_t start_minute; /* after midnight, on the pump's clock */
    uint16_t basal_rate;   /* milliunits an hour */
    uint32_t carb_ratio;   /* 1000 x grams a unit */
    uint16_t target_bg;    /* mg/dL */
    uint16_t isf;          /* mg/dL a unit */
} td_idp_segment_t;

typedef struct {
    uint8_t id;
    uint8_t n_segments;
    bool carb_entry;
    char name[TD_IDP_NAME];    /* padded with zeros, not ended by one */
    uint16_t insulin_duration; /* minutes */
    uint16_t max_bolus;        /* milliunits */
    td_idp_segment_t segments[TD_IDP_SEGMENTS_MAX];
} td_idp_profile_t;

/* What a pump tells of: each kind has its own 64-bit status bitmask. */
typedef enum {
    TD_NOTE_NONE = 0,
    TD_NOTE_REMINDER,
    TD_NOTE_ALERT,
    TD_NOTE_ALARM,
    TD_NOTE_CGM_ALERT,
    TD_NOTE_MALFUNCTION,
} td_note_t;

#define TD_ALERTS_MAX 8
#define TD_ALERT_LOW_INSULIN 0  /* alert bits */
#define TD_ALERT_LOW_POWER 2
#define TD_ALARM_OCCLUSION 2    /* alarm bits */
#define TD_ALARM_RESUME_PUMP 18
#define TD_ALARM_RESUME_PUMP2 23

typedef struct {
    uint32_t id;
    uint32_t fault_id; /* a malfunction's code */
    uint8_t category;  /* td_note_t */
    uint8_t bit;
} td_alert_t;

/* The history log keeps its newest records in a ring: sequence numbers go on
 * counting, and a record that has left the ring is not sent again
 * (faketandem keeps them all). The ring is the platform's to give
 * (tandem_history_ring), as large as it has memory for: with five-minute
 * basal records a day is some 300. The newest TD_HISTORY_SAVED are also
 * kept in the saved state, and are what a restart starts with; a pump with
 * no ring keeps only those. A record is stored without its sequence number,
 * which its place in the ring gives: type (2 bytes), pump time (4), then the
 * 16 bytes that are its own. */
#define TD_HISTORY_SAVED 96
#define TD_HISTORY_STORED 22
#define TD_HISTORY_RECORD 26 /* as sent */

/* What survives a restart. Saved as one blob: keep it under about 4 KB. */
typedef struct {
    uint32_t magic;
    uint16_t version;
    char serial[TD_SERIAL_MAX];    /* digits */
    char pairing_code[8];          /* the 6 digits the pump shows */
    uint8_t pairing_state;         /* td_pairing_state_t */
    bool paired;                   /* long_term_key is a finished pairing's */
    uint8_t long_term_key[TD_JPAKE_SECRET];
    uint8_t api_major, api_minor;

    /* The clock: what setting it moved it by, from the board's local time. */
    int32_t clock_adjust_s;

    /* Basal. A temp rate is a percent of the profile's. */
    uint16_t profile_rate;         /* milliunits an hour: the profile segment in force */
    bool temp_active;
    uint8_t temp_percent;
    uint16_t temp_rate_id;
    int64_t temp_start_ms, temp_end_ms; /* 0: none */
    uint16_t next_temp_rate_id;
    bool suspended;
    bool basal_cycle;              /* writes a BasalDelivery record every five minutes */

    /* The bolus running, and the last one that ended. */
    bool bolus_active;
    uint8_t bolus_source;
    int8_t bolus_type;
    uint32_t bolus_id;
    uint32_t bolus_total;          /* milliunits */
    double bolus_delivered;        /* units */
    int64_t bolus_start_ms;
    uint32_t next_bolus_id;
    bool last_bolus_valid;
    uint8_t last_bolus_source;
    int8_t last_bolus_type;
    uint8_t last_bolus_end_reason;
    uint32_t last_bolus_id;
    uint32_t last_bolus_requested; /* milliunits */
    double last_bolus_delivered;   /* units */
    int64_t last_bolus_end_ms;
    uint32_t last_bolus_since_reset;

    /* The body of the pump. */
    double reservoir;              /* units */
    uint8_t battery;               /* percent */
    uint8_t cgm_sensor_type;       /* as SetSensorTypeRequest left it: kept, and read by nothing */

    /* Settings the phone writes. */
    bool closed_loop;              /* Control-IQ */
    int8_t control_iq_mode;
    uint8_t weight;                /* kg */
    uint8_t total_daily_insulin;   /* units */
    uint32_t max_bolus, max_bolus_default; /* milliunits */
    uint32_t max_basal, max_basal_default; /* milliunits an hour */
    int8_t quick_bolus_enabled, quick_bolus_entry_type;
    uint16_t quick_bolus_units, quick_bolus_carbs;
    int8_t annun_quick_bolus, annun_bolus, annun_reminder, annun_alert, annun_alarm;
    bool sleep_schedule_written;
    td_idp_profile_t profiles[TD_IDP_PROFILES_MAX];
    uint8_t n_profiles;

    /* Alerts, alarms and the rest, standing. */
    td_alert_t alerts[TD_ALERTS_MAX];
    uint8_t n_alerts;
    uint32_t last_alert_id;

    uint32_t history_next;         /* the sequence number the next record gets */
    uint8_t history_count;         /* of the newest records, kept here */
    uint8_t history[TD_HISTORY_SAVED][TD_HISTORY_STORED];
} tandem_state_t;

typedef struct {
    void *ctx;
    int64_t (*now_ms)(void *ctx);       /* Unix milliseconds */
    int32_t (*utc_offset)(void *ctx);   /* the board's local zone, seconds east of UTC */
    void (*random)(void *ctx, uint8_t *out, size_t n);
    /* One notification, already cut to the link's MTU. Only called for a
     * characteristic the phone has subscribed to. */
    void (*notify)(void *ctx, td_chr_t chr, const uint8_t *p, size_t n);
    void (*disconnect)(void *ctx);
    void (*save)(void *ctx, const tandem_state_t *st);
    void (*log)(void *ctx, const char *msg);
} tandem_io_t;

/* Pairing: where the JPAKE exchange stands. */
typedef enum {
    TD_JPAKE_IDLE = 0,
    TD_JPAKE_AWAIT_1B,
    TD_JPAKE_AWAIT_2,
    TD_JPAKE_AWAIT_3,
    TD_JPAKE_AWAIT_4,
} td_jpake_step_t;

/* Insulin given, kept while it acts: a bolus, or what basal delivery gave
 * above or below the profile's rate. */
#define TD_IOB_BOLUSES_MAX 64
#define TD_IOB_DEVIATIONS_MAX 80
typedef struct {
    int64_t at_ms;
    double units;
    uint32_t bolus_id;
} td_iob_dose_t;

/* The five-minute basal cycle: at each boundary a BasalDelivery record and
 * the cycle's insulin, and after it the day's total and a DailyBasal record. */
#define TD_CYCLE_EVENTS_MAX 8
typedef struct {
    int64_t at_ms;
    double units;
    uint8_t kind;
} td_cycle_event_t;

typedef struct {
    int64_t through_ms; /* written up to here */
    int64_t next_ms;    /* the next boundary */
    double rate;        /* units an hour, the latest cycle's */
    td_cycle_event_t events[TD_CYCLE_EVENTS_MAX];
    uint8_t n_events;
    double daily_total;
    int64_t daily_day;
    uint8_t pcm;        /* Control-IQ's pump control mode */
    bool crossed_while_suspended;
    int8_t segment;     /* the profile segment in force, -1 before the first look */
} td_basal_cycle_t;

/* Changing the cartridge, filling the tubing and the cannula: where the
 * procedure stands. */
typedef enum {
    TD_WORKFLOW_NONE = 0,
    TD_WORKFLOW_CHANGE_CARTRIDGE,
    TD_WORKFLOW_FILL_TUBING,
} td_workflow_t;

typedef struct {
    uint8_t workflow;         /* td_workflow_t */
    uint8_t change_tx_id, fill_tx_id, cannula_tx_id;
    bool ready_to_change;
    bool detecting, loaded;   /* a new cartridge being checked, or checked and waiting for its tubing fill */
    bool fill_button_down;
    bool cannula_filling;
    uint8_t detect_step;
    double inserted_units;
    double fill_units;
    double cannula_units;
    int64_t fill_held_since_ms;
    /* When each timed step is due; 0 when it is not waiting. */
    int64_t ready_at_ms, detect_at_ms, fill_limit_at_ms, cannula_at_ms;
} td_cartridge_t;

typedef struct tandem {
    tandem_state_t st;
    const tandem_io_t *io;
    int64_t started_ms;          /* when the pump last reset: its time since reset counts from here */
    /* The connection. */
    bool connected;
    uint16_t att_mtu;
    bool subscribed[TD_CHR_COUNT];
    td_reassembly_t rx[TD_CHR_COUNT];
    /* The session: made by pairing, gone with the connection. */
    bool authenticated;
    uint8_t auth_key[TD_KEY_MAX];
    size_t auth_key_len;
    td_jpake_step_t jpake_step;
    td_jpake_t *jpake;
    bool jpake_quick;            /* rounds 3 and 4 alone, from the long-term key */
    bool jpake_round2_failed;
    uint8_t jpake_client1[TD_JPAKE_ROUND1];
    uint8_t jpake_server1[TD_JPAKE_ROUND1];
    uint8_t jpake_secret[TD_JPAKE_SECRET];
    uint8_t jpake_nonce3[8];
    /* Saving: at the next tick after a change, and now and then while
     * delivery only wears the reservoir and the battery down. */
    bool dirty;
    bool drifted;
    int64_t saved_ms;
    /* Delivery, a tick at a time. None of it survives a restart. */
    int64_t last_tick_ms;
    double battery_drain;        /* the fraction of a percent drained and not yet taken */
    bool low_reservoir_raised, low_battery_raised;
    uint32_t history_streams;    /* HistoryLogRequests answered: the next stream's id */
    td_iob_dose_t iob_boluses[TD_IOB_BOLUSES_MAX];
    td_iob_dose_t iob_deviations[TD_IOB_DEVIATIONS_MAX];
    uint8_t n_iob_boluses, n_iob_deviations;
    td_basal_cycle_t cycle;
    td_cartridge_t cartridge;
    /* The history log's ring, when the platform gave one. */
    uint8_t (*history_ring)[TD_HISTORY_STORED];
    uint32_t history_capacity, history_kept;
} tandem_t;

/* The pump faketandem starts as: serial 11223344, pairing code 123456. */
void tandem_state_default(tandem_state_t *st);
/* A new pump: a serial and a pairing code of its own, not yet paired, showing its code. */
void tandem_state_fresh(tandem_state_t *st, const tandem_io_t *io);
bool tandem_state_valid(const tandem_state_t *st);
void tandem_init(tandem_t *p, const tandem_state_t *st, const tandem_io_t *io);
/* Gives the pump a ring of capacity records for its history log, which it
 * starts with the records it saved. After tandem_init; the ring is the
 * caller's to keep for as long as the pump runs. */
void tandem_history_ring(tandem_t *p, uint8_t (*ring)[TD_HISTORY_STORED], uint32_t capacity);
uint32_t tandem_history_kept(const tandem_t *p); /* records the pump can still send */
/* About once a second. */
void tandem_tick(tandem_t *p);

/* The radio's side. tandem_on_connect is false, and the link is to be
 * dropped, when the pump takes no connection. */
bool tandem_on_connect(tandem_t *p, uint16_t att_mtu);
void tandem_on_mtu(tandem_t *p, uint16_t att_mtu);
void tandem_on_disconnect(tandem_t *p);
void tandem_on_subscribe(tandem_t *p, td_chr_t chr, bool on);
/* One ATT write: a fragment of a message, or a qualifying event's acknowledgement. */
void tandem_on_write(tandem_t *p, td_chr_t chr, const uint8_t *data, size_t n);

/* The control panel. */
void tandem_set_pairing_state(tandem_t *p, td_pairing_state_t state);
bool tandem_set_pairing_code(tandem_t *p, const char *six_digits);
void tandem_forget_pairing(tandem_t *p); /* the long-term key: the phone has to pair again */
/* The advertised name: "Tandem Mobi <last three of the serial>". */
void tandem_name(const tandem_state_t *st, char out[24]);
uint32_t tandem_time_since_reset(const tandem_t *p);
/* Seconds since 2008-01-01 on the pump's own clock, which keeps local time. */
uint32_t tandem_pump_time(const tandem_t *p);

/* The pump's body, from the control panel. */
void tandem_set_reservoir(tandem_t *p, double units);
void tandem_set_battery(tandem_t *p, int percent);
/* The five-minute basal cycle and its history records: off in a pump as
 * faketandem starts one. Turning it on writes the first record at once. */
void tandem_set_basal_cycle(tandem_t *p, bool on);
/* The pump raises an alert, an alarm, a reminder, a CGM alert or a
 * malfunction (which has a fault code), and tells the phone. False if it
 * already stands. */
bool tandem_raise(tandem_t *p, td_note_t category, uint8_t bit, uint32_t fault_id);
/* The user's side of a cartridge change: the pump has drawn its plunger back
 * (it also does by itself, five seconds in), a cartridge holding this much
 * goes in, and the button that fills the tubing is held or let go. False
 * when the pump is not at that point of the procedure. */
bool tandem_cartridge_ready(tandem_t *p);
bool tandem_cartridge_insert(tandem_t *p, double units);
bool tandem_fill_tubing_button(tandem_t *p, bool down);

/* The pump as JSON, for the panel. Returns its length, or 0 when cap is too little. */
size_t tandem_status_json(tandem_t *p, char *out, size_t cap);

/* For tests: a session with this key, as a finished pairing leaves it. */
void tandem_set_authenticated(tandem_t *p, const uint8_t *key, size_t key_len);
/* The session key a pairing ends with: HMAC-SHA256(HMAC-SHA256(nonce, secret), 01),
 * as pumpX2 and TandemKit derive it. */
void td_session_key(const uint8_t nonce[8], const uint8_t secret[TD_JPAKE_SECRET], uint8_t out[32]);
