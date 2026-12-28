/*
 * The simulated CGM on the board: wires the portable G6/G7 engine (cgmsim)
 * to the radio, the clock and flash, ticks it once a second, and takes the
 * control panel's commands. A CareSens Air (air.c) takes its readings from
 * the same glucose model and has its own radio half (ble_air_*).
 *
 * TEST EQUIPMENT ONLY: the readings are made up. Never let an app that
 * controls a real pump or pod read them.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>

#include "app.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "cgm";

static cgm_t cgm;
static air_t air;
static air_replay_t replay; /* the recording built in, if any (AIR_REPLAY_DIR) */
#ifdef AIR_REPLAY_EMBEDDED
extern const uint8_t air_replay_bin_start[] asm("_binary_air_replay_bin_start");
extern const uint8_t air_replay_bin_end[] asm("_binary_air_replay_bin_end");
#endif
static SemaphoreHandle_t mu;

static int64_t now_s(void *ctx)
{
    return (int64_t)time(NULL);
}

static void log_line(void *ctx, const char *msg)
{
    ESP_LOGI(TAG, "%s", msg);
}

/* Each subscribe, write and notification. Compiled out unless the build's
 * CONFIG_LOG_MAXIMUM_LEVEL is DEBUG; then esp_log_level_set("cgm", ESP_LOG_DEBUG). */
static void debug_line(void *ctx, const char *msg)
{
    ESP_LOGD(TAG, "%s", msg);
}

static int32_t utc_offset(void *ctx)
{
    time_t t = time(NULL);
    struct tm lt, ut;
    localtime_r(&t, &lt);
    gmtime_r(&t, &ut);
    lt.tm_isdst = 0;
    return (int32_t)difftime(mktime(&lt), mktime(&ut));
}

/* What the simulated pump has put into the virtual person, hundredths of a
 * unit. The YpsoPump counts everything it delivers. The pod counts only its
 * boluses, so its running basal is added here at the person's basal need
 * (its temp basals are not modelled). */
static bool ypso_pump;
static int64_t pod_basal_milli; /* thousandths of a hundredth */
static int64_t pod_basal_last;

static int64_t pump_insulin(void *ctx)
{
    if (ypso_pump) {
        return ypso_app_delivered();
    }
    const dash_state_t *p = pod_state();
    if (!p) {
        return 0; /* a Medtrum base or a Tandem pump: its delivery is not modelled here */
    }
    int64_t now = (int64_t)time(NULL);
    if (pod_basal_last && p->paired && p->basal_active && !p->fault && p->reservoir > 0) {
        int64_t dt = now - pod_basal_last;
        if (dt > 0 && dt < 3600) {
            uint16_t need = cgm.st.basal_need ? cgm.st.basal_need : 80;
            pod_basal_milli += dt * need * 1000 / 3600;
        }
    }
    pod_basal_last = now;
    return (int64_t)p->delivered * 5 + pod_basal_milli / 1000;
}

/* Each reading of the glucose model goes into the Air's record store. A
 * forced Dexcom state leaves no glucose: the panel's value stands in. */
static void on_reading(void *ctx, const cgm_reading_t *r)
{
    air_add_reading(&air, r->seq, r->glucose ? r->glucose : cgm.st.glucose);
}

static const air_io_t air_io = {
    .send = ble_air_send,
    .disconnect = ble_air_disconnect,
    .advertise = ble_air_advertise,
    .forget_bond = ble_air_forget,
    .now = now_s,
    .save = store_save_air,
    .log = log_line,
    .adv_active = ble_air_adv_active,
};

static const cgm_io_t io = {
    .send = ble_cgm_send,
    .disconnect = ble_cgm_disconnect,
    .advertise = ble_cgm_advertise,
    .now = now_s,
    .save = store_save_cgm,
    .log = log_line,
    .debug = debug_line,
    .utc_offset = utc_offset,
    .pump_insulin = pump_insulin,
    .on_reading = on_reading,
};

#define LOCKED(stmt)                           \
    do {                                       \
        xSemaphoreTake(mu, portMAX_DELAY);     \
        stmt;                                  \
        xSemaphoreGive(mu);                    \
    } while (0)

static void tick_task(void *arg)
{
    for (int i = 0;; i++) {
        if (i % 10 == 0) {
            LOCKED(cgm_tick(&cgm); air_tick(&air));
            ble_adv_watch((int64_t)time(NULL)); /* outside the lock: it may start a set */
        }
        if (i % 600 == 300) {
            ble_diag_line(); /* once a minute */
        }
        LOCKED(air_service(&air)); /* the Air's queued notifications, a few at a time */
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

void cgm_app_start(void)
{
    mu = xSemaphoreCreateMutex();
    ypso_pump = store_load_pump() == 1;
    cgm_state_t st;
    if (!store_load_cgm(&st)) {
        memset(&st, 0, sizeof st);
        st.version = CGM_STATE_VERSION;
        st.kind = CGM_OFF;
    }
    cgm_init(&cgm, &st, &io);
    air_state_t as;
    if (!store_load_air(&as)) {
        air_state_fresh(&as, NULL, 0, (int64_t)time(NULL));
    }
    air_init(&air, &as, &air_io, st.kind == CGM_AIR);
#ifdef AIR_REPLAY_EMBEDDED
    if (air_replay_open(&replay, air_replay_bin_start, (size_t)(air_replay_bin_end - air_replay_bin_start))) {
        air_set_replay_data(&air, &replay);
        ESP_LOGI(TAG, "CareSens Air: a recording of %u records is built in, for replay", (unsigned)replay.count);
    } else {
        ESP_LOGE(TAG, "CareSens Air: the built-in recording is not a replay file: synthetic values only");
        air_set_replay_data(&air, NULL);
    }
#else
    air_set_replay_data(&air, NULL);
#endif
    uint8_t key[AIR_KEY_LEN];
    if (store_load_air_key(key)) {
        air_set_key(&air, key);
        memset(key, 0, sizeof key);
    }
    air_set_signal_loss(&air, st.signal_loss);
    if (st.kind != CGM_OFF) {
        char name[16];
        cgm_name(&st, name);
        ESP_LOGW(TAG, "simulating a %s, %s: made-up readings, for test phones only",
                 st.kind == CGM_G6 ? "Dexcom G6" : st.kind == CGM_G7 ? "Dexcom G7" : "CareSens Air", name);
    }
    if (st.kind == CGM_AIR) {
        ESP_LOGW(TAG, "CareSens Air (simulated) PIN %06u; app key %s", (unsigned)air.st.pin,
                 air.key_set ? "set" : "not set: the C0 01 key check is skipped");
    }
    xTaskCreatePinnedToCore(tick_task, "cgm", 4096, NULL, 4, NULL, tskNO_AFFINITY);
}

void cgm_app_on_connect(void)
{
    LOCKED(cgm_on_connect(&cgm));
}

void cgm_app_on_disconnect(void)
{
    LOCKED(cgm_on_disconnect(&cgm); cgm_tick(&cgm));
}

void cgm_app_on_subscribe(cgm_chr_t chr, bool on)
{
    LOCKED(cgm_on_subscribe(&cgm, chr, on));
}

void cgm_app_on_write(cgm_chr_t chr, const uint8_t *p, size_t n)
{
    LOCKED(cgm_on_write(&cgm, chr, p, n));
}

size_t cgm_app_on_read(cgm_chr_t chr, uint8_t *out, size_t cap)
{
    size_t n;
    LOCKED(n = cgm_on_read(&cgm, chr, out, cap));
    return n;
}

bool cgm_app_display_status(sim_status_t *s)
{
    uint8_t kind, state;
    bool connected, signal_loss;
    uint16_t glucose = 0;
    char id[sizeof cgm.st.id];
    uint32_t pin = 0;
    bool ended = false, replaying = false;
    char shown[24] = "";
    LOCKED({
        kind = cgm.st.kind;
        memcpy(id, cgm.st.id, sizeof id);
        state = cgm_current_state(&cgm.st, now_s(NULL));
        connected = cgm.connected;
        signal_loss = cgm.st.signal_loss;
        if (cgm.st.n_hist) {
            glucose = cgm.st.hist[cgm.st.n_hist - 1].glucose;
        }
        if (kind == CGM_AIR) {
            /* The Air has its own links, and its own end */
            connected = false;
            for (int i = 0; i < AIR_CONNS; i++) {
                connected |= air.conn[i].used;
            }
            pin = air.st.pin;
            ended = air.st.ended;
            /* A replay sends the recording, not the glucose model: show what
             * an app should show for it. */
            replaying = air_shown_now(&air, shown, sizeof shown);
        }
    });
    if (kind == CGM_OFF) {
        return false;
    }
    snprintf(s->name, sizeof s->name, "%s", kind == CGM_G6 ? "G6" : kind == CGM_G7 ? "G7" : "Air");
    s->connected = connected;
    /* The pairing code: a G6's transmitter ID (typed into the app), what
     * follows DXCM in a G7's name, or an Air's 6-digit PIN */
    id[sizeof id - 1] = 0;
    if (kind == CGM_AIR) {
        snprintf(s->code, sizeof s->code, "%06lu", (unsigned long)(pin % 1000000));
        snprintf(s->code_label, sizeof s->code_label, "pin");
    } else {
        snprintf(s->code, sizeof s->code, "%s", id);
        snprintf(s->code_label, sizeof s->code_label, "tx");
    }
    if (ended) {
        snprintf(s->state, sizeof s->state, "ended");
        return true;
    }
    const char *w;
    switch (state) {
    case CGM_STATE_OK: w = NULL; break;
    case CGM_STATE_WARMUP: w = "warmup"; break;
    case CGM_STATE_STOPPED: w = "stopped"; break;
    case CGM_STATE_G6_SESSION_FAILURE: w = "sess failed"; break;
    case CGM_STATE_G7_TEMPORARY_ISSUE: w = "temp issue"; break;
    case CGM_STATE_G7_EXPIRED: w = "expired"; break;
    case CGM_STATE_G7_FAILED: w = "failed"; break;
    case CGM_STATE_G7_SESSION_ENDED: w = "ended"; break;
    default:
        snprintf(s->state, sizeof s->state, "state %u", state);
        return true;
    }
    if (signal_loss) {
        snprintf(s->state, sizeof s->state, "signal loss");
    } else if (w) {
        snprintf(s->state, sizeof s->state, "%s", w);
    } else if (replaying) {
        snprintf(s->state, sizeof s->state, "%s", shown);
    } else if (glucose) {
        snprintf(s->state, sizeof s->state, "%u mg/dL", glucose);
    } else {
        snprintf(s->state, sizeof s->state, "no reading");
    }
    return true;
}

size_t cgm_app_status_json(char *out, size_t cap)
{
    size_t n;
    xSemaphoreTake(mu, portMAX_DELAY);
    n = cgm_status_json(&cgm, out, cap);
    if (n && cgm.st.kind == CGM_AIR && n + 8 < cap) {
        /* {...} becomes {..., "air": {...}} */
        n--;
        int k = snprintf(out + n, cap - n, ",\"air\":");
        size_t m = k > 0 ? air_status_json(&air, out + n + k, cap - n - k - 1) : 0;
        if (m) {
            n += (size_t)k + m;
            out[n++] = '}';
            out[n] = 0;
        } else {
            n = 0;
        }
    }
    xSemaphoreGive(mu);
    return n;
}

/* ---- the CareSens Air's radio half ----------------------------------------------------- */

bool cgm_app_is_air(void)
{
    return cgm.st.kind == CGM_AIR;
}

bool air_app_on_connect(int slot, const air_peer_t *peer)
{
    bool ok;
    LOCKED(ok = air_on_connect(&air, slot, peer));
    return ok;
}

void air_app_on_disconnect(int slot)
{
    LOCKED(air_on_disconnect(&air, slot));
}

void air_app_on_mtu(int slot, uint16_t mtu)
{
    LOCKED(air_on_mtu(&air, slot, mtu));
}

void air_app_on_subscribe(int slot, air_chr_t chr, bool on)
{
    LOCKED(air_on_subscribe(&air, slot, chr, on));
}

void air_app_on_identity(int slot, const air_peer_t *id)
{
    LOCKED(air_on_identity(&air, slot, id));
}

bool air_app_pair_allowed(int slot)
{
    bool ok;
    LOCKED(ok = air_pair_allowed(&air, slot));
    return ok;
}

bool air_app_may_pair(int slot, uint32_t *pin)
{
    bool ok;
    LOCKED(ok = air_may_pair(&air, slot); *pin = air.st.pin);
    return ok;
}

bool air_app_on_encrypted(int slot, const air_peer_t *id, bool authenticated)
{
    air_bond_t b;
    LOCKED(b = air_on_encrypted(&air, slot, id, authenticated, false));
    return b < AIR_REFUSE_LIMIT;
}

int air_app_on_write(int slot, air_chr_t chr, const uint8_t *p, size_t n)
{
    int rc;
    LOCKED(rc = air_on_write(&air, slot, chr, p, n));
    return rc;
}

size_t air_app_on_read(int slot, air_chr_t chr, uint8_t *out, size_t cap)
{
    size_t n;
    LOCKED(n = air_on_read(&air, slot, chr, out, cap));
    return n;
}

/* ---- the panel's commands -------------------------------------------------------- */

/* The number after "key": in a small JSON object, or false. */
static bool json_number(const char *j, const char *key, long *out)
{
    char pat[24];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(j, pat);
    if (!p) {
        return false;
    }
    p += strlen(pat);
    while (*p == ' ' || *p == ':') {
        p++;
    }
    char *end;
    long v = strtol(p, &end, 10);
    if (end == p) {
        if (strncmp(p, "true", 4) == 0) {
            v = 1;
        } else if (strncmp(p, "false", 5) == 0) {
            v = 0;
        } else {
            return false;
        }
    }
    *out = v;
    return true;
}

static bool json_bool(const char *j, const char *key, bool dflt)
{
    long v;
    return json_number(j, key, &v) ? v != 0 : dflt;
}

/* The app key: 32 characters as text (it is used by its bytes, as Juggluco
 * does), or 64 hex digits. */
static bool parse_key(const char *s, uint8_t key[AIR_KEY_LEN])
{
    size_t n = strlen(s);
    if (n == AIR_KEY_LEN) {
        memcpy(key, s, AIR_KEY_LEN);
        return true;
    }
    if (n != 2 * AIR_KEY_LEN) {
        return false;
    }
    for (int i = 0; i < AIR_KEY_LEN; i++) {
        unsigned v;
        char h[3] = {s[2 * i], s[2 * i + 1], 0};
        char *end;
        v = (unsigned)strtoul(h, &end, 16);
        if (*end) {
            return false;
        }
        key[i] = (uint8_t)v;
    }
    return true;
}

static bool json_str(const char *j, const char *key, char *out, size_t cap)
{
    char pat[24];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(j, pat);
    if (!p) {
        return false;
    }
    p += strlen(pat);
    while (*p == ' ' || *p == ':') {
        p++;
    }
    if (*p++ != '"') {
        return false;
    }
    size_t n = 0;
    while (*p && *p != '"' && n + 1 < cap) {
        out[n++] = *p++;
    }
    out[n] = 0;
    return *p == '"';
}

/* The CareSens Air's panel commands ("air..."). NULL, or what was wrong. */
static const char *air_command(const char *cmd, const char *body)
{
    long a, b;
    if (strcmp(cmd, "airPin") == 0) {
        if (!json_number(body, "pin", &a) || a < 1 || a > 999999) {
            return "the PIN is 6 digits";
        }
        LOCKED(air_set_pin(&air, (uint32_t)a));
    } else if (strcmp(cmd, "airRules") == 0) {
        if (!json_number(body, "deviceChanges", &a) || a < 0 || a > 20) {
            return "deviceChanges is 0 to 20";
        }
        if (!json_number(body, "maxConns", &b) || (b != 1 && b != 2)) {
            return "maxConns is 1 or 2";
        }
        LOCKED(air_set_rules(&air, (uint8_t)a, json_bool(body, "refusePrevious", true),
                             json_bool(body, "sameRepairCounts", false), (uint8_t)b));
    } else if (strcmp(cmd, "airBehaviour") == 0) {
        if (!json_number(body, "sw", &a) || a < 13 || a > 15) {
            return "sw is 13, 14 or 15 (software 1.3 to 1.5)";
        }
        if (!json_number(body, "handshakeResult", &b) || b < 0 || b > 3) {
            b = 0;
        }
        uint8_t accept = (json_bool(body, "acceptStart", true) ? AIR_ACCEPT_START : 0) |
                         (json_bool(body, "acceptTime", true) ? AIR_ACCEPT_TIME : 0);
        LOCKED(air_set_behaviour(&air, (uint8_t)a, accept, json_bool(body, "pushHeld", false), (uint8_t)b));
    } else if (strcmp(cmd, "airSwitches") == 0) {
        LOCKED(air_set_switches(&air, json_bool(body, "gap", false), json_bool(body, "crcError", false),
                                json_bool(body, "ended", false)));
    } else if (strcmp(cmd, "airKey") == 0) {
        char text[2 * AIR_KEY_LEN + 2] = "";
        uint8_t key[AIR_KEY_LEN];
        json_str(body, "key", text, sizeof text);
        if (!text[0]) {
            store_save_air_key(NULL);
            LOCKED(air_set_key(&air, NULL));
            ESP_LOGW(TAG, "CareSens Air: app key cleared: the C0 01 key check is skipped");
        } else if (!parse_key(text, key)) {
            return "the key is 32 characters, or 64 hex digits";
        } else {
            store_save_air_key(key);
            LOCKED(air_set_key(&air, key));
            memset(key, 0, sizeof key);
            ESP_LOGW(TAG, "CareSens Air: app key set (kept in NVS, never shown)");
        }
        memset(text, 0, sizeof text);
    } else if (strcmp(cmd, "airHangUp") == 0) {
        LOCKED(air_set_hang_up(&air, json_bool(body, "on", true)));
    } else if (strcmp(cmd, "airBurst") == 0) {
        LOCKED(air_set_burst(&air, json_bool(body, "on", true)));
    } else if (strcmp(cmd, "airForgetBond") == 0) {
        LOCKED(air_forget_bond(&air, json_bool(body, "resetChanges", false)));
    } else if (strcmp(cmd, "airReset") == 0) {
        LOCKED(air_reset(&air));
    } else {
        return "unknown CGM command";
    }
    return NULL;
}

/* {"command": "cgmNew", "kind": 0|6|7|10, "id": "81AB7Q", "serial", "pin"},
 * "cgmGlucose" {glucose, trend}, "cgmState" {state}, "cgmSignalLoss" {on},
 * "cgmSkipWarmup", "cgmAnubis" {on}, "cgmBattery" {level 0-2}, "cgmForceAdvertise", "cgmStopAdvertise", "cgmForceReading", and the Air's "air..." commands.
 * Returns NULL, or what was wrong. */
const char *cgm_app_command(const char *body)
{
    char cmd[24], id[8] = "";
    long a, b;
    if (!json_str(body, "command", cmd, sizeof cmd)) {
        return "want {\"command\": ...}";
    }
    if (strncmp(cmd, "air", 3) == 0) {
        return air_command(cmd, body);
    }
    if (strcmp(cmd, "cgmNew") == 0) {
        if (!json_number(body, "kind", &a) || (a != CGM_OFF && a != CGM_G6 && a != CGM_G7 && a != CGM_AIR)) {
            return "kind is 0 (off), 6 (G6), 7 (G7) or 10 (CareSens Air)";
        }
        uint8_t old = cgm.st.kind;
        const char *old_name = old == CGM_G6 ? "G6" : old == CGM_G7 ? "G7" : old == CGM_AIR ? "CareSens Air" : "CGM (none)";
        json_str(body, "id", id, sizeof id);
        if (a == CGM_G6 && id[0] && !cgm_valid_g6_id(id)) {
            return "a G6 transmitter id is 6 capital letters and digits";
        }
        if (a == CGM_AIR) {
            char serial[AIR_SERIAL_LEN + 2] = "";
            long pin = 0, ahead = 0;
            bool want_replay = json_bool(body, "replay", false);
            json_str(body, "serial", serial, sizeof serial);
            json_number(body, "pin", &pin);
            json_number(body, "ahead", &ahead);
            if (want_replay && !air.replay_data) {
                return "this firmware has no recording to replay (built without AIR_REPLAY_DIR)";
            }
            if (ahead < 0 || ahead > AIR_STORE - 1) {
                return "ahead is 0 to 143 records";
            }
            if (serial[0] && !air_valid_serial(serial)) {
                return "a serial is 10 to 12 capital letters and digits (blank: a made-up ZZSIM one)";
            }
            if (pin < 0 || pin > 999999) {
                return "the PIN is 6 digits (blank: random)";
            }
            xSemaphoreTake(mu, portMAX_DELAY);
            air_new_sensor(&air, serial[0] ? serial : NULL, (uint32_t)pin);
            size_t sn = strlen(air.st.serial);
            cgm_new_sensor(&cgm, CGM_AIR, air.st.serial + sn - 4); /* the readings; hangs up a Dexcom link */
            if (want_replay && air_start_replay(&air, (uint16_t)ahead)) {
                /* One clock for both: the glucose model's readings say when
                 * each recorded record is due. */
                cgm.st.activated = cgm.st.session_start = cgm.st.warmup_done = air.st.activated;
                cgm.st.next_n = 0;
                cgm.st.n_hist = 0;
                store_save_cgm(NULL, &cgm.st);
            } else if (cgm.st.activated != air.st.activated) {
                /* One clock here too: a record is made on the second it is
                 * stamped with, which is the second the burst starts at. */
                cgm.st.activated = cgm.st.session_start = air.st.activated;
                store_save_cgm(NULL, &cgm.st);
            }
            air_set_on(&air, true);
            xSemaphoreGive(mu);
            ble_forget_half(true, old_name); /* a new sensor: the CGM's bonds go, the pump's stay */
            return NULL;
        }
        LOCKED(air_set_on(&air, false); cgm_new_sensor(&cgm, (cgm_kind_t)a, id[0] ? id : NULL));
        ble_forget_half(true, old_name);
    } else if (strcmp(cmd, "cgmGlucose") == 0) {
        if (!json_number(body, "glucose", &a) || a < 40 || a > 400) {
            return "glucose is 40 to 400 mg/dL";
        }
        if (!json_number(body, "trend", &b)) {
            b = 0;
        }
        if (b < -50 || b > 50) {
            return "trend is -50 to 50 tenths of mg/dL per minute";
        }
        LOCKED(cgm_set_glucose(&cgm, (uint16_t)a, (int8_t)b));
    } else if (strcmp(cmd, "cgmState") == 0) {
        if (!json_number(body, "state", &a) || a < 0 || a > 255) {
            return "state is 0 (automatic) or an algorithm state";
        }
        LOCKED(cgm_set_state(&cgm, (uint8_t)a));
    } else if (strcmp(cmd, "cgmSignalLoss") == 0) {
        if (!json_number(body, "on", &a)) {
            return "want {\"on\": true|false}";
        }
        LOCKED(cgm_set_signal_loss(&cgm, a != 0); air_set_signal_loss(&air, a != 0));
    } else if (strcmp(cmd, "cgmPattern") == 0) {
        long pattern, source = 0, isf = 0, icr = 0, basal = 0;
        if (!json_number(body, "pattern", &pattern) || (pattern != 0 && pattern != 1)) {
            return "pattern is 0 (manual) or 1 (virtual person)";
        }
        json_number(body, "source", &source);
        json_number(body, "isf", &isf);
        json_number(body, "icr", &icr);
        json_number(body, "basalNeed", &basal);
        if ((source != 0 && source != 1) || isf < 0 || isf > 400 || icr < 0 || icr > 100 || basal < 0 ||
            basal > 500) {
            return "source 0 (the person's own) or 1 (the pump's); isf up to 400, icr up to 100, basalNeed up to 500";
        }
        LOCKED(cgm_set_pattern(&cgm, (cgm_pattern_t)pattern, (cgm_insulin_t)source, (uint16_t)isf, (uint16_t)icr,
                               (uint16_t)basal));
    } else if (strcmp(cmd, "cgmEat") == 0) {
        if (!json_number(body, "grams", &a) || a < 1 || a > 200) {
            return "grams is 1 to 200";
        }
        LOCKED(cgm_eat(&cgm, (uint16_t)a));
    } else if (strcmp(cmd, "cgmExercise") == 0) {
        if (!json_number(body, "minutes", &a) || a < 5 || a > 240) {
            return "minutes is 5 to 240";
        }
        LOCKED(cgm_exercise(&cgm, (uint16_t)a));
    } else if (strcmp(cmd, "cgmAnubis") == 0) {
        if (!json_number(body, "on", &a)) {
            return "want {\"on\": true|false}";
        }
        LOCKED(cgm_set_anubis(&cgm, a != 0));
    } else if (strcmp(cmd, "cgmBattery") == 0) {
        if (!json_number(body, "level", &a) || a < 0 || a > 2) {
            return "level is 0 (normal), 1 (low) or 2 (very low)";
        }
        LOCKED(cgm_set_battery(&cgm, (cgm_battery_t)a));
    } else if (strcmp(cmd, "cgmForceAdvertise") == 0) {
        LOCKED(cgm_force_advertise(&cgm));
    } else if (strcmp(cmd, "cgmStopAdvertise") == 0) {
        LOCKED(cgm_stop_advertise(&cgm));
    } else if (strcmp(cmd, "cgmForceReading") == 0) {
        LOCKED(cgm_force_reading(&cgm));
    } else if (strcmp(cmd, "cgmSkipWarmup") == 0) {
        LOCKED(cgm_skip_warmup(&cgm));
    } else {
        return "unknown CGM command";
    }
    return NULL;
}
