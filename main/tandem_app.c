/*
 * The simulated Tandem pump on the board: wires the portable engine
 * (tandemsim) to the radio, the clock and flash, hands it what the phone
 * writes, ticks it once a second, and takes the control panel's commands.
 *
 * The phone's writes are handled here, not in the Bluetooth host's task:
 * pairing's elliptic-curve work takes long enough to hold that task up.
 *
 * TEST EQUIPMENT ONLY: it delivers nothing. Its pairing code and keys are its
 * own, made at random.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "app.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "tandem";

/* An sdkconfig from before the option has no value for it until the next configure. */
#ifndef CONFIG_ESPSIM_TANDEM_HISTORY
#define CONFIG_ESPSIM_TANDEM_HISTORY 1024
#endif

/* Made when the board is a Tandem pump, and only then: as any other pump the
 * board keeps this memory. */
static tandem_t *pump;
static uint8_t (*history)[TD_HISTORY_STORED];
static SemaphoreHandle_t mu;

#define LOCKED(stmt)                       \
    do {                                   \
        xSemaphoreTake(mu, portMAX_DELAY); \
        stmt;                              \
        xSemaphoreGive(mu);                \
    } while (0)

static int64_t now_ms(void *ctx)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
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

static void random_bytes(void *ctx, uint8_t *out, size_t n)
{
    esp_fill_random(out, n);
}

static void notify(void *ctx, td_chr_t chr, const uint8_t *p, size_t n)
{
    ble_tandem_notify(chr, p, n);
}

static void disconnect(void *ctx)
{
    ble_tandem_disconnect();
}

static void log_line(void *ctx, const char *msg)
{
    ESP_LOGI(TAG, "%s", msg);
}

static const tandem_io_t io = {
    .now_ms = now_ms,
    .utc_offset = utc_offset,
    .random = random_bytes,
    .notify = notify,
    .disconnect = disconnect,
    .save = store_save_tandem,
    .log = log_line,
};

/* What the advertisement says follows the pump: its name, and whether it is
 * showing its pairing code. */
static void advertise(void)
{
    char name[24];
    tandem_name(&pump->st, name);
    ble_tandem_advertise((td_pairing_state_t)pump->st.pairing_state, name);
}

static void handle(const tandem_ev_t *ev)
{
    switch (ev->type) {
    case TANDEM_EV_CONNECTED:
        if (!tandem_on_connect(pump, ev->number)) {
            ESP_LOGW(TAG, "the pump is taking no connection: dropping the phone");
            ble_tandem_disconnect();
        }
        break;
    case TANDEM_EV_DISCONNECTED:
        tandem_on_disconnect(pump);
        break;
    case TANDEM_EV_MTU:
        tandem_on_mtu(pump, ev->number);
        break;
    case TANDEM_EV_SUBSCRIBE:
        tandem_on_subscribe(pump, (td_chr_t)ev->chr, ev->number != 0);
        break;
    case TANDEM_EV_WRITE:
        tandem_on_write(pump, (td_chr_t)ev->chr, ev->data, ev->len);
        break;
    }
}

static void tandem_task(void *arg)
{
    static tandem_ev_t ev; /* too large for the stack to hold twice over */
    TickType_t last_tick = xTaskGetTickCount();
    for (;;) {
        TickType_t since = xTaskGetTickCount() - last_tick;
        TickType_t wait = since >= pdMS_TO_TICKS(1000) ? 0 : pdMS_TO_TICKS(1000) - since;
        if (ble_tandem_next_event(&ev, wait)) {
            LOCKED(handle(&ev));
        }
        if (xTaskGetTickCount() - last_tick >= pdMS_TO_TICKS(1000)) {
            last_tick = xTaskGetTickCount();
            LOCKED(tandem_tick(pump));
        }
    }
}

const tandem_state_t *tandem_app_state(void)
{
    return &pump->st;
}

/* (Re)starts the pump from st, with its history ring. */
static void start_pump(const tandem_state_t *st)
{
    tandem_init(pump, st, &io);
    tandem_history_ring(pump, history, CONFIG_ESPSIM_TANDEM_HISTORY);
}

void tandem_app_start(void)
{
    pump = calloc(1, sizeof *pump);
    tandem_state_t *st = malloc(sizeof *st);
    if (!pump || !st) {
        ESP_LOGE(TAG, "no memory for the Tandem pump");
        abort();
    }
    /* The history log's ring. Without it the pump keeps only the records it saves. */
    history = calloc(CONFIG_ESPSIM_TANDEM_HISTORY, sizeof *history);
    if (!history) {
        ESP_LOGW(TAG, "no memory for %d history records: keeping the newest %d", CONFIG_ESPSIM_TANDEM_HISTORY,
                 TD_HISTORY_SAVED);
    }
    mu = xSemaphoreCreateMutex();
    if (!store_load_tandem(st)) {
        tandem_state_fresh(st, &io);
        store_save_tandem(NULL, st);
        ESP_LOGI(TAG, "a new Tandem pump");
    }
    start_pump(st);
    free(st);
    char name[24];
    tandem_name(&pump->st, name);
    ESP_LOGW(TAG, "simulating %s, serial %s: delivers nothing, for test phones only", name, pump->st.serial);
    ESP_LOGW(TAG, "pairing code %s%s", pump->st.pairing_code, pump->st.paired ? " (a phone has paired)" : "");
    ESP_LOGI(TAG, "history: %lu records kept, room for %d", (unsigned long)tandem_history_kept(pump),
             history ? CONFIG_ESPSIM_TANDEM_HISTORY : TD_HISTORY_SAVED);
}

/* The status screen: the pairing code while the pump shows it and no phone
 * is on, then what the pump is doing. */
void tandem_app_display_status(sim_status_t *s)
{
    bool connected, authenticated, suspended, showing_code, alarm = false;
    double reservoir;
    char code[sizeof s->code];
    LOCKED({
        connected = pump->connected;
        authenticated = pump->authenticated;
        suspended = pump->st.suspended;
        reservoir = pump->st.reservoir;
        showing_code = pump->st.pairing_state >= TD_PAIR_STEP1;
        snprintf(code, sizeof code, "%s", pump->st.pairing_code);
        for (int i = 0; i < pump->st.n_alerts; i++) {
            alarm |= pump->st.alerts[i].category == TD_NOTE_ALARM || pump->st.alerts[i].category == TD_NOTE_MALFUNCTION;
        }
    });
    snprintf(s->name, sizeof s->name, "Mobi");
    s->connected = connected;
    if (showing_code) {
        memcpy(s->code, code, sizeof s->code);
        snprintf(s->code_label, sizeof s->code_label, "pin");
    }
    if (connected && !authenticated) {
        snprintf(s->state, sizeof s->state, "pairing");
    } else if (alarm) {
        snprintf(s->state, sizeof s->state, "alarm");
    } else if (suspended) {
        snprintf(s->state, sizeof s->state, "suspended");
    } else {
        snprintf(s->state, sizeof s->state, "%.2fU left", reservoir);
    }
}

/* Once the radio is up: its event queue is made by ble_start(), and the task
 * waits on it from the start (on a one-core C3, before app_main goes on). */
void tandem_app_advertise(void)
{
    LOCKED(advertise());
    /* The pairing's elliptic-curve arithmetic runs on this stack. */
    xTaskCreatePinnedToCore(tandem_task, "tandem", 12288, NULL, 5, NULL, tskNO_AFFINITY);
}

/* ---- the panel -------------------------------------------------------------------- */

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
        return false;
    }
    *out = v;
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

size_t tandem_app_status_json(char *out, size_t cap)
{
    if (mu == NULL) {
        return 0;
    }
    size_t n;
    LOCKED(n = tandem_status_json(pump, out, cap));
    return n;
}

static bool json_double(const char *j, const char *key, double *out)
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
    double v = strtod(p, &end);
    if (end == p) {
        return false;
    }
    *out = v;
    return true;
}

static bool json_flag(const char *j, const char *key, bool *out)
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
    if (strncmp(p, "true", 4) == 0) {
        *out = true;
    } else if (strncmp(p, "false", 5) == 0) {
        *out = false;
    } else {
        return false;
    }
    return true;
}

/* Pairing: {"command": "tandemPairingCode", "code": "123456"},
 * "tandemPairingState" {state: 0 not discoverable | 1 discoverable | 2 showing
 * its code | 3}, "tandemForget" (the phone's pairing), "tandemNew" (another
 * pump). The pump's body: "tandemReservoir" {units}, "tandemBattery"
 * {percent}, "tandemBasalCycle" {on}, "tandemRaise" {category: 1 reminder | 2
 * alert | 3 alarm | 4 CGM alert | 5 malfunction, bit, fault}. A cartridge
 * change the app has started: "tandemCartridgeInsert" {units},
 * "tandemFillButton" {down}. Returns NULL, or what was wrong. */
const char *tandem_app_command(const char *body)
{
    if (mu == NULL) {
        return "the board is not a Tandem pump";
    }
    char cmd[32], code[16];
    long v;
    if (!json_str(body, "command", cmd, sizeof cmd)) {
        return "want {\"command\": ...}";
    }
    const char *err = NULL;
    if (strcmp(cmd, "tandemPairingCode") == 0) {
        if (!json_str(body, "code", code, sizeof code)) {
            return "code is six digits";
        }
        LOCKED({
            if (!tandem_set_pairing_code(pump, code)) {
                err = "code is six digits";
            }
        });
    } else if (strcmp(cmd, "tandemPairingState") == 0) {
        if (!json_number(body, "state", &v) || v < TD_NOT_DISCOVERABLE || v > TD_PAIR_STEP2) {
            return "state is 0 (not discoverable), 1 (discoverable), 2 or 3 (pairing)";
        }
        LOCKED({
            tandem_set_pairing_state(pump, (td_pairing_state_t)v);
            advertise();
        });
    } else if (strcmp(cmd, "tandemForget") == 0) {
        LOCKED(tandem_forget_pairing(pump));
    } else if (strcmp(cmd, "tandemNew") == 0) {
        LOCKED({
            if (pump->connected) {
                ble_tandem_disconnect();
                tandem_on_disconnect(pump);
            }
            tandem_state_t *st = malloc(sizeof *st);
            if (st) {
                tandem_state_fresh(st, &io);
                start_pump(st);
                free(st);
                store_save_tandem(NULL, &pump->st);
            } else {
                err = "no memory to make a new pump";
            }
            advertise();
        });
        ESP_LOGI(TAG, "a new Tandem pump");
    } else if (strcmp(cmd, "tandemReservoir") == 0) {
        double units;
        if (!json_double(body, "units", &units) || units < 0 || units > 300) {
            return "units is 0 to 300";
        }
        LOCKED(tandem_set_reservoir(pump, units));
    } else if (strcmp(cmd, "tandemBattery") == 0) {
        if (!json_number(body, "percent", &v) || v < 0 || v > 100) {
            return "percent is 0 to 100";
        }
        LOCKED(tandem_set_battery(pump, (int)v));
    } else if (strcmp(cmd, "tandemBasalCycle") == 0) {
        bool on;
        if (!json_flag(body, "on", &on)) {
            return "on is true or false";
        }
        LOCKED(tandem_set_basal_cycle(pump, on));
    } else if (strcmp(cmd, "tandemRaise") == 0) {
        long category, bit, fault = 0;
        if (!json_number(body, "category", &category) || category < TD_NOTE_REMINDER ||
            category > TD_NOTE_MALFUNCTION || !json_number(body, "bit", &bit) || bit < 0 || bit > 63) {
            return "category is 1 (reminder), 2 (alert), 3 (alarm), 4 (CGM alert) or 5 (malfunction); bit is 0 to 63";
        }
        json_number(body, "fault", &fault);
        LOCKED({
            if (!tandem_raise(pump, (td_note_t)category, (uint8_t)bit, (uint32_t)fault)) {
                err = "the pump is already showing that, or is showing as many as it keeps";
            }
        });
    } else if (strcmp(cmd, "tandemCartridgeInsert") == 0) {
        double units;
        if (!json_double(body, "units", &units)) {
            return "units is what the new cartridge holds";
        }
        LOCKED({
            if (!tandem_cartridge_insert(pump, units)) {
                err = "the pump is not waiting for a cartridge: start the change in the app, and wait for it to be ready";
            }
        });
    } else if (strcmp(cmd, "tandemFillButton") == 0) {
        bool down;
        if (!json_flag(body, "down", &down)) {
            return "down is true or false";
        }
        LOCKED({
            if (!tandem_fill_tubing_button(pump, down)) {
                err = "the pump is not filling its tubing: start that in the app";
            }
        });
    } else {
        return "unknown Tandem command";
    }
    return err;
}
