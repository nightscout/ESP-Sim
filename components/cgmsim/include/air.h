/*
 * A simulated i-SENS CareSens Air CGM, as a Bluetooth central's code sees one,
 * for testing a CareSens Air driver (rockit's) without a real sensor.
 *
 * TEST EQUIPMENT ONLY: the raw readings are made up from the panel's glucose
 * by a synthetic mapping that is NOT the vendor's. Never let an app that
 * controls a real pump or pod read them. Not medical advice.
 *
 * The protocol follows Juggluco's open code (GPL-3.0-or-later,
 * Common/src/dex/java/tk/glucodata/AirGattCallback.java and
 * Common/src/main/cpp/air/{air.hpp,java.cpp}, Copyright (C) 2021 Jaap
 * Korthals Altes), not a sensor. Several sensor-side behaviours are inferred
 * and UNVERIFIED (README, "CareSens Air"); each is a setting here.
 *
 * "CareSens Air" is a trademark of i-SENS, Inc. This is an independent tool,
 * not made or endorsed by i-SENS.
 *
 * Portable C: the platform supplies an air_io_t (radio, clock, storage). The
 * AES is mbedTLS's, as for the pod.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "air_replay.h"

/* The ten characteristics Juggluco uses, all c4deXXXX-5a9d-11e9-8647-d663bd873d93. */
typedef enum {
    AIR_CHR_INFO1 = 0,    /* 7e96, under service 7bda: read only in Juggluco's debug path */
    AIR_CHR_MODEL,        /* 83c8: model number (string) */
    AIR_CHR_SERIAL,       /* 8544: the serial (string) */
    AIR_CHR_FW,           /* 86a2: firmware revision (string; Juggluco wants >= "500.300.1.1") */
    AIR_CHR_HW,           /* 87e2: hardware revision (string) */
    AIR_CHR_SW,           /* 89ae: software revision ("1.5"): picks the handshake */
    AIR_CHR_MANUFACTURER, /* 8af8: manufacturer (string) */
    AIR_CHR_RECORDS,      /* 9b74, under service 9a20: C4/C5, both ways ("char11") */
    AIR_CHR_CONTROL,      /* 9ee4, under service 9dc2: C0 01/02, C2, C3, CC, CD ("char21") */
    AIR_CHR_HANDSHAKE,    /* c61c, under service 9dc2: C0 03, software 1.5 and later ("char22") */
    AIR_CHR_COUNT,
} air_chr_t;

/* Which of the ten need an encrypted, authenticated (PIN) link: the record
 * stream and the control point (Juggluco bonds before it uses them). The
 * strings and the handshake point are read before the bond. */
static inline bool air_chr_secure(air_chr_t c)
{
    return c == AIR_CHR_RECORDS || c == AIR_CHR_CONTROL;
}

#define AIR_SERIAL_LEN 12
#define AIR_STORE 144        /* records kept: 12 hours, as the sensor (manual) */
#define AIR_SAMPLES 30       /* raw ADC values per record, one every 10 s */
#define AIR_INTERVAL 300     /* seconds per record */
#define AIR_RECORD_LEN 84    /* C5 01 */
#define AIR_INFO_LEN 726     /* the sensor info, C2 01..02 payloads, the CRC in its last 2 bytes */
#define AIR_APPINFO_LEN 41   /* C0 01 answer from software 1.5: the vendor app 1.2.18 reads all 41 */
#define AIR_APPINFO_LEN_OLD 30 /* C0 01 answer before software 1.5: no QC, key check or what follows */
#define AIR_HANDSHAKE_LEN 35 /* C0 03, both ways */
#define AIR_AUTH_LEN 18      /* C0 01 from the app, fw 1.4 and later: C0 01 + 16 bytes */
#define AIR_KEY_LEN 32       /* the vendor app key: AES-256 */
#define AIR_CONNS 2
#define AIR_PREVIOUS 4       /* earlier bond holders remembered for "switching back fails" */
#define AIR_SESSION (15 * 86400)
#define AIR_STATE_VERSION 2 /* 2: the replay flag */
#define AIR_HANG_UP_TICKS 3 /* air_service calls (100 ms each on the board) of quiet after the records */

/* The factory ycept and slope the sim's info gives (made up, inside the vendor calculation's
 * ranges). The raw values themselves come from air_adc_table.h (package SIM-AIR-ADC): per record
 * band, the steady value the phone's calculation turns into each mg/dL, so an app running it
 * shows the intended glucose (40-400 mg/dL) at every age of the session, not only the first day. */
#define AIR_ADC_BASE 1987
#define AIR_ADC_PER_MGDL_X100 1349

typedef struct {
    uint8_t type; /* 0 public, 1 random */
    uint8_t val[6];
} air_peer_t;

typedef struct {
    uint32_t seq;
    uint32_t t;      /* the sensor's clock when it was made (Unix seconds once synced) */
    uint16_t glucose; /* mg/dL at the record's end */
    uint16_t g0;      /* mg/dL at its start (the record before's), for the 30 samples */
} air_rec_t;

/* What survives a restart. The vendor app key is NOT in here (air_set_key). */
typedef struct {
    uint8_t version;
    char serial[AIR_SERIAL_LEN + 1];
    uint32_t pin;          /* the 6-digit LE passkey */
    uint8_t sw;            /* software revision x10: 13, 14, 15 */
    uint8_t addr[6];       /* random static address */
    int64_t activated;     /* Unix seconds */
    bool clock_synced;     /* C3 02 seen: the sensor clock is Unix time; before, seconds since start */
    int64_t clock_offset;  /* synced: sensor clock = now + offset */
    uint32_t user_id;      /* C0 02 */
    bool started;          /* C0 02 accepted */
    /* The one bond slot. */
    bool bonded;
    air_peer_t peer;
    uint8_t changes_used;
    uint8_t n_prev;
    air_peer_t prev[AIR_PREVIOUS];
    /* Settings (UNVERIFIED behaviours: see the README). */
    uint8_t device_changes;  /* re-pairings to a new central allowed; default 1 */
    bool refuse_previous;    /* an earlier bond holder cannot pair again; default on */
    bool same_repair_counts; /* the bond holder pairing again uses a change; default off */
    uint8_t max_conns;       /* 1 (default) or 2 */
    uint8_t accept;          /* AIR_ACCEPT_*: state-changing commands the sim takes */
    bool push_held;          /* new records pushed on a held link; default off */
    uint8_t handshake_result; /* C0 03's last byte: 0 OK (default), 1 device, 2 app id, 3 reconnect */
    /* Panel switches. */
    bool gap;       /* records are not stored (their sequence numbers are skipped) */
    bool crc_error; /* the sensor info goes out with a wrong CRC */
    bool ended;     /* the sensor has ended: C0 01 is answered with CC 02, no records */
    /* Records, oldest first. */
    uint16_t n_rec;
    air_rec_t rec[AIR_STORE];
    uint32_t last_seq; /* the newest record made, stored or skipped */
    /* Replaying a recorded session (air_replay.h) instead of the synthetic
     * values: its sensor info, start values and raw values. Record k of the
     * recording is this sensor's record k. */
    bool replay;
} air_state_t;

#define AIR_ACCEPT_START 0x01 /* C0 02: set app info / start */
#define AIR_ACCEPT_TIME 0x02  /* C3 02: time sync */

/* The bond decision when a link is encrypted. */
typedef enum {
    AIR_BOND_OK = 0,       /* reconnect of the bond holder with its keys */
    AIR_BOND_FIRST,        /* the first pairing */
    AIR_BOND_SAME,         /* the bond holder paired again (it lost its keys) */
    AIR_BOND_CHANGE,       /* a new central replaced the old: one device change used */
    AIR_REFUSE_LIMIT,      /* "Device Change limit exceeded" */
    AIR_REFUSE_PREVIOUS,   /* an earlier bond holder tried to come back */
    AIR_REFUSE_STALE,      /* encrypted with keys this sensor does not hold */
    AIR_REFUSE_UNAUTH,     /* paired without the PIN (Just Works) */
} air_bond_t;

/* air_on_write's answer, for the radio to turn into an ATT error. */
#define AIR_WRITE_OK 0
#define AIR_WRITE_AUTH 1    /* insufficient authentication */
#define AIR_WRITE_IGNORED 2 /* not a characteristic that takes writes */

typedef struct {
    void *ctx;
    /* Notify p on chr to connection conn (0..AIR_CONNS-1). */
    void (*send)(void *ctx, int conn, air_chr_t chr, const uint8_t *p, size_t n);
    void (*disconnect)(void *ctx, int conn);
    void (*advertise)(void *ctx, bool on, const char *name, const uint8_t addr[6]);
    /* Delete the radio's stored keys for this central (the bond slot moved). */
    void (*forget_bond)(void *ctx, const air_peer_t *peer);
    int64_t (*now)(void *ctx);
    void (*save)(void *ctx, const air_state_t *st);
    void (*log)(void *ctx, const char *msg);
    /* Whether the radio is really advertising (NULL: trust our own flag). A
     * connection that never comes up ends the advertising set without a
     * connect event; this is how the sim notices. */
    bool (*adv_active)(void *ctx);
} air_io_t;

typedef struct {
    bool used;
    bool encrypted;    /* and authenticated, and the bond holder */
    bool pairing;      /* the PIN was asked for on this link */
    bool key_failed;   /* the C0 01 key check failed: no records */
    bool asked;        /* a C4 01 this link: a held link gets new records (push_held) */
    uint16_t notify;   /* 1 << air_chr_t */
    uint16_t mtu;
    air_peer_t peer;   /* the address it connected from */
    air_peer_t id;     /* its identity, when the radio resolved that address with a kept IRK */
    bool id_known;
    uint32_t req_last; /* C4 01's sequence number */
    int16_t info_pos;  /* sensor info being sent: next byte, -1 none */
    uint16_t send_left;
    uint32_t send_after; /* records with a greater seq are sent */
    int64_t last_rx;     /* the central's last write */
    int64_t done_at;     /* its records went out (or there were none), 0 not yet */
    uint8_t quiet;       /* air_service calls since then with nothing from the central */
} air_conn_t;

typedef struct {
    air_state_t st;
    const air_io_t *io;
    air_conn_t conn[AIR_CONNS];
    uint8_t key[AIR_KEY_LEN];
    bool key_set;
    uint8_t key_check;  /* AIR_KEY_* of the last C0 01 */
    bool on;            /* an Air is the board's CGM */
    bool signal_loss;   /* not advertising */
    bool advertising;
    uint16_t guard_count;
    char guard_last[80];
    int64_t adv_lost_since; /* the radio stopped advertising without a connect event: since then */
    /* Hang up ~300 ms after the records went out with the central quiet
     * (default on): bench 2026-12-06, a phone that had released the Air kept
     * its link up until the sim hung up, and its pump connect in that gap
     * was dropped. The board is one radio: its controller takes one
     * link per phone, so while a phone holds the Air's link it cannot reach
     * the board's pump. A real Air is a radio of its own. */
    bool hang_up;
    /* Advertise as the sensor does (default on): one connectable burst of
     * AIR_BURST_LEN s each minute, at the second its records are made
     * (air_burst_second), and none while a link is up. Bench 2026-12-07
     * (rockit driver package AIR-FIRST-READING): a worn sensor, scanned for
     * 45 minutes, advertised once a minute for 4.2-4.9 s, starting within
     * +/-0.25 s of the same second; its records fell on that second, the
     * burst about half a second after. So a record can be read in the burst
     * of the minute it is made in. Off: advertise whenever there is room for
     * a link (as before). */
    bool burst;
    air_bond_t last_bond;
    int64_t last_bond_t;
    const air_replay_t *replay_data; /* built into the firmware, or NULL */
} air_t;

/* The sensor's advertising burst: every AIR_BURST_PERIOD s, AIR_BURST_LEN s
 * long (measured 4.2-4.9 s; the sim's tick is 1 s, so its burst is 5 ticks). */
#define AIR_BURST_PERIOD 60
#define AIR_BURST_LEN 5

#define AIR_KEY_NONE 0    /* no C0 01 yet */
#define AIR_KEY_PASSED 1
#define AIR_KEY_FAILED 2
#define AIR_KEY_SKIPPED 3 /* no key entered: the check was skipped */
#define AIR_KEY_LEGACY 4  /* software below 1.4: no key check */

/* A fresh sensor. serial NULL: a made-up one ("ZZSIM" + 7 digits, clearly
 * not a real serial). pin 0: random. */
void air_state_fresh(air_state_t *st, const char *serial, uint32_t pin, int64_t now);
bool air_valid_serial(const char *serial);
/* "CSAir " + the serial's last 4 characters, as Juggluco matches it. */
void air_name(const air_state_t *st, char out[16]);

void air_init(air_t *a, const air_state_t *st, const air_io_t *io, bool on);
/* The vendor app key, from the panel or NVS (NULL: none; the check is skipped). */
void air_set_key(air_t *a, const uint8_t key[AIR_KEY_LEN]);
/* About once a second: advertising, the session's end. */
void air_tick(air_t *a);
/* Often (every 50-100 ms): sends what is queued, a few notifications at a time. */
void air_service(air_t *a);
/* A new reading from the glucose model: seq counts from 1 at activation. */
void air_add_reading(air_t *a, uint32_t seq, uint16_t glucose);

/* From the radio. conn is the slot 0..AIR_CONNS-1 the radio keeps per link. */
bool air_on_connect(air_t *a, int conn, const air_peer_t *peer); /* false: refuse (busy) */
void air_on_disconnect(air_t *a, int conn);
void air_on_mtu(air_t *a, int conn, uint16_t mtu);
void air_on_subscribe(air_t *a, int conn, air_chr_t chr, bool on);
/* The radio resolved the link's private address to a kept central's
 * identity (its IRK is in the resolving list): the bond rules use that. */
void air_on_identity(air_t *a, int conn, const air_peer_t *id);
/* Whether the bond rules let this link's central pair now (logs a refusal;
 * changes nothing). The radio asks it before dropping that central's own
 * keys for a new pairing, so a refused pairing leaves the bond as it was. */
bool air_pair_allowed(air_t *a, int conn);
/* The PIN is about to be asked for: false means refuse the pairing now. */
bool air_may_pair(air_t *a, int conn);
/* The link is encrypted: id is the central's identity address, new_pairing
 * whether keys were just made (else stored keys were used). */
air_bond_t air_on_encrypted(air_t *a, int conn, const air_peer_t *id, bool authenticated, bool new_pairing);
int air_on_write(air_t *a, int conn, air_chr_t chr, const uint8_t *p, size_t n);
size_t air_on_read(air_t *a, int conn, air_chr_t chr, uint8_t *out, size_t cap);

/* The control panel. */
void air_new_sensor(air_t *a, const char *serial, uint32_t pin);
void air_set_on(air_t *a, bool on);
void air_set_signal_loss(air_t *a, bool on);
void air_set_pin(air_t *a, uint32_t pin);
void air_set_switches(air_t *a, bool gap, bool crc_error, bool ended);
void air_set_rules(air_t *a, uint8_t device_changes, bool refuse_previous, bool same_repair_counts, uint8_t max_conns);
void air_set_behaviour(air_t *a, uint8_t sw, uint8_t accept, bool push_held, uint8_t handshake_result);
void air_set_hang_up(air_t *a, bool on);
/* Advertise in a burst once a minute, as the sensor does (on), or always. */
void air_set_burst(air_t *a, bool on);
/* The second of the minute (0-59) this sensor's burst starts at: the second
 * its records are made at, fixed for a sensor from its start. */
int air_burst_second(const air_state_t *st);
void air_forget_bond(air_t *a, bool reset_changes); /* the slot empties (and the counter, if asked) */
/* The recorded session this firmware carries (NULL: none). */
void air_set_replay_data(air_t *a, const air_replay_t *r);
/* After air_new_sensor: replay the recording from its first record, the
 * sensor started `ahead` records ago (0-143: that many are there at once, for
 * backfill). False: no recording in this firmware. */
bool air_start_replay(air_t *a, uint16_t ahead);
bool air_replaying(const air_t *a);
void air_reset(air_t *a);                           /* CD 02 to the link, and the bond forgotten */
size_t air_status_json(const air_t *a, char *out, size_t cap); /* an object, no key material */
/* What this Air is sending, in words, while it replays a recording: what an
 * app's calculation should show for the newest record ("261 mg/dL", "below
 * range", ...), or "not in the recording". False when it is not replaying:
 * then the glucose model's value is what the raw values are made from. A
 * panel or screen shows this in place of the model's glucose, which a replay
 * does not send. */
bool air_shown_now(const air_t *a, char *out, size_t cap);
const char *air_bond_name(air_bond_t b);

/* ---- exposed for tests ------------------------------------------------------ */

/* CRC-16/CCITT-FALSE: polynomial 0x1021, init 0xFFFF; "123456789" -> 0x29B1. */
uint16_t air_crc16(const uint8_t *p, size_t n);
/* The app's C0 01 for software 1.4+: C0 01 || AES-256-CBC(key, IV, serial, PKCS#7),
 * IV = the serial's last 6, last 6 again, last 4 (16 ASCII bytes). */
bool air_auth_frame(const uint8_t key[AIR_KEY_LEN], const char *serial, uint8_t out[AIR_AUTH_LEN]);
/* The sensor info: AIR_INFO_LEN bytes, its CRC (big-endian) in the last 2. */
void air_info_blob(const air_state_t *st, bool corrupt, uint8_t out[AIR_INFO_LEN]);
/* A C5 01 record frame. */
size_t air_record_frame(const air_state_t *st, const air_rec_t *r, uint8_t out[AIR_RECORD_LEN]);
/* The same from a recording: its raw values and temperature for record r->seq. */
size_t air_replay_frame(const air_state_t *st, const air_replay_t *rp, const air_rec_t *r,
                        uint8_t out[AIR_RECORD_LEN]);
/* The sensor info with the recording's info first. */
void air_replay_info_blob(const air_replay_t *rp, bool corrupt, uint8_t out[AIR_INFO_LEN]);
/* The C2 chunk payload sizes: 72, 157, 205, 205, 87 (Juggluco copies the
 * first 72, 157 and 205 into the calculation's device info). */
extern const uint16_t air_info_chunks[5];
/* The synthetic ADC value of sample i (0..29) of a record. */
uint16_t air_adc(const air_rec_t *r, int i);
/* The raw value (no noise) for g10 tenths of a mg/dL at record seq: the table's band for seq,
 * interpolated between whole mg/dL, extended past 40 and 400 on the end slopes. */
uint16_t air_adc_of(uint32_t seq, int32_t g10);
/* The table band record seq reads from. */
int air_adc_band(uint32_t seq);
/* The sensor's clock now. */
uint32_t air_sensor_time(const air_state_t *st, int64_t now);
