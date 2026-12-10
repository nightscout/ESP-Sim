/*
 * The simulated Medtrum Nano patch on the board: wires the portable patch
 * core (components/medtrumpatch) to the radio, the clock and flash, runs the
 * connect session and the delivery commands, and takes the control panel's
 * commands.
 *
 * TEST EQUIPMENT ONLY: it delivers nothing, and what it reports is made up.
 * Never use it, or an app paired to it, for therapy.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "app.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "medtrum_serial.h"

static const char *TAG = "medtrum";

/* The default base serial: the bytes the app reads out of the advertisement,
 * in the order the panel shows it. Reversed and decrypted they are MD0201
 * (200U) or MD8301 (300U). The panel pivots either without a rebuild. */
#if CONFIG_ESPSIM_MEDTRUM_300
#define MEDTRUM_DEFAULT_SN \
    { 0x52, 0xDF, 0x16, 0x14 }
#define MEDTRUM_DEFAULT_UNITS 300
#else
#define MEDTRUM_DEFAULT_SN \
    { 0x4A, 0x12, 0xD8, 0x28 }
#define MEDTRUM_DEFAULT_UNITS 200
#endif

/* The full record log (MEDTRUM_LOG_CAP records, 16 KB) lives in PSRAM, where
 * the board has it, so internal RAM stays with Wi-Fi, Bluetooth and the web
 * server. Without PSRAM the patch keeps its small built-in log
 * (MEDTRUM_LOG_SMALL records) instead. */
static medtrum_rec_t *log_storage;

/* The patch and the buffers its run loop and flash writes use: made when the
 * board is a Medtrum base, and only then. flush_st and log_buf hold what the
 * next flash write takes, copied under the lock and written outside it;
 * flush_mu keeps two writers apart. */
static struct medtrum_mem {
    medtrum_patch_t patch;
    medtrum_request_t req;
    medtrum_saved_t flush_st;
    medtrum_saved_log_t log_buf;
} *mt;

/* After every medtrum_patch_init, which forgets the attached storage. */
static void attach_log(void)
{
    if (log_storage != NULL) {
        medtrum_log_attach(&mt->patch, log_storage, MEDTRUM_LOG_CAP);
    }
}
static SemaphoreHandle_t mu;

/* The model as last committed to flash, so the run loop can save the drift the
 * tick produces without a commit per tick. */
static medtrum_status_t saved_status;
static medtrum_delivery_t saved_delivery;
static int64_t saved_at_ms;
/* The log tail as last committed: saved again only when the log grew. */
static uint16_t saved_log_newest;
static uint16_t saved_log_patch;

/* A command or a panel change that must reach flash: written by the run loop
 * after the phone has its answer, at most every FLUSH_MS. A flash write can
 * take tens of milliseconds (more when NVS has to erase a page), and it used to
 * sit between a command and its answer, under the lock the radio and the web
 * server share. A hard power cut loses at most FLUSH_MS of changes; a restart
 * through the panel (medtrum_app_flush) loses none. */
static bool dirty;
#define FLUSH_MS 10000

/* What the next flash write holds, copied under the lock and written outside
 * it. Static: too big for a stack. flush_mu keeps two writers apart. */
static SemaphoreHandle_t flush_mu;

/* The draw moves the reservoir every tick; a minute's lag after a hard reboot
 * is honest, where a save per tick would wear the flash for nothing. */
#define TICK_SAVE_MS 60000

static int64_t now_ms(void *ctx)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static void random_bytes(void *ctx, uint8_t *p, size_t n)
{
    esp_fill_random(p, n);
}

static void log_line(void *ctx, const char *msg)
{
    ESP_LOGI(TAG, "%s", msg);
}

static const medtrum_io_t io = {
    .ctx = NULL,
    .next_event = ble_medtrum_next_event,
    .notify = ble_medtrum_notify,
    .disconnect = ble_medtrum_disconnect,
    .advertise = ble_medtrum_advertise,
    .now_ms = now_ms,
    .random = random_bytes,
    .log = log_line,
};

#define LOCKED(stmt)                       \
    do {                                   \
        xSemaphoreTake(mu, portMAX_DELAY); \
        stmt;                              \
        xSemaphoreGive(mu);                \
    } while (0)

/* The panel and the app's serial field show patch.sn as typed (4A12D828); the
 * advertisement must carry it reversed (28 D8 12 4A), because MedtrumKit
 * compares the advertisement with the reverse of the typed serial. */
static void advertise_now(void)
{
    uint8_t sn[4];
    medtrum_serial_advert_bytes(mt->patch.sn, sn);
    io.advertise(io.ctx, true, sn);
}

/* ---- persistence -------------------------------------------------------- */

/* Under the lock: copies the newest MEDTRUM_LOG_SAVE records into log_buf.
 * Returns false when the log has not changed since the last save. */
static bool snapshot_log_tail(void)
{
    uint16_t newest = medtrum_log_newest(&mt->patch);
    if (newest == saved_log_newest && mt->patch.log.patch_id == saved_log_patch) {
        return false;
    }
    memset(&mt->log_buf, 0, sizeof mt->log_buf);
    mt->log_buf.magic = MEDTRUM_LOG_MAGIC;
    mt->log_buf.patch_id = mt->patch.log.patch_id;
    if (newest != 0) {
        uint16_t oldest = medtrum_log_oldest(&mt->patch);
        uint16_t n = (uint16_t)(newest - oldest + 1);
        if (n > MEDTRUM_LOG_SAVE) {
            n = MEDTRUM_LOG_SAVE;
        }
        mt->log_buf.first_seq = (uint16_t)(newest - n + 1);
        mt->log_buf.count = n;
        for (uint16_t i = 0; i < n; i++) {
            mt->log_buf.recs[i] = *medtrum_log_get(&mt->patch, (uint16_t)(mt->log_buf.first_seq + i));
        }
    }
    saved_log_newest = newest;
    saved_log_patch = mt->patch.log.patch_id;
    return true;
}

/* Under the lock: the model has changed and must reach flash. */
static void save_state(void)
{
    dirty = true;
}

/* Writes what changed, if it is due: a command's change FLUSH_MS after the
 * last write, the tick's drift TICK_SAVE_MS after it; `force` writes either
 * now. Takes the lock only to copy; the flash write runs outside it, so
 * neither the radio nor the web server waits on it. */
static void flush_state(bool force)
{
    xSemaphoreTake(flush_mu, portMAX_DELAY);
    bool write = false, write_log = false;
    xSemaphoreTake(mu, portMAX_DELAY);
    {
        int64_t now = now_ms(NULL);
        bool drift = memcmp(&saved_status, &mt->patch.status, sizeof saved_status) != 0 ||
                     memcmp(&saved_delivery, &mt->patch.delivery, sizeof saved_delivery) != 0;
        if ((dirty && (force || now - saved_at_ms >= FLUSH_MS)) ||
            (drift && (force || now - saved_at_ms >= TICK_SAVE_MS))) {
            mt->flush_st = (medtrum_saved_t){
                .magic = MEDTRUM_STATE_MAGIC,
                .version = MEDTRUM_STATE_VERSION,
                .device_type = mt->patch.device_type,
                .status = mt->patch.status,
                .delivery = mt->patch.delivery,
            };
            memcpy(mt->flush_st.sn, mt->patch.sn, 4);
            memcpy(mt->flush_st.sw_version, mt->patch.sw_version, 3);
            write_log = snapshot_log_tail();
            saved_status = mt->patch.status;
            saved_delivery = mt->patch.delivery;
            saved_at_ms = now;
            dirty = false;
            write = true;
        }
    }
    xSemaphoreGive(mu);
    if (write) {
        int64_t t0 = now_ms(NULL);
        store_save_medtrum(NULL, &mt->flush_st);
        if (write_log) {
            store_save_medtrum_log(&mt->log_buf);
        }
        int64_t took = now_ms(NULL) - t0;
        if (took > 100) {
            ESP_LOGW(TAG, "saving the patch%s took %lld ms", write_log ? " and its log" : "", (long long)took);
        }
    }
    xSemaphoreGive(flush_mu);
}

void medtrum_app_flush(void)
{
    if (mu != NULL) {
        flush_state(true);
    }
}

/* A fresh patch identity, as the reference assigns on activation. The app
 * validates every later notification against a 16-bit patch id
 * (basal.patchId / storage.patchId), so only the low two bytes are random;
 * the high two stay zero. */
static void assign_patch_id(void)
{
    uint8_t id[4] = {0, 0, 0, 0};
    esp_fill_random(id, 2);
    medtrum_patch_set_patch_id(&mt->patch, id);
}

bool medtrum_app_state_valid(const medtrum_saved_t *st)
{
    return st->magic == MEDTRUM_STATE_MAGIC && st->version == MEDTRUM_STATE_VERSION;
}

/* ---- requests ----------------------------------------------------------- */

/* Reassembles one write and answers it. Returns true when the status should be
 * notified (a request was handled), and *count is the response's fragments. */
static bool on_write(const uint8_t *data, size_t n, medtrum_frag_t *frags, int *count)
{
    if (!medtrum_request_feed(&mt->req, data, n)) {
        return false;
    }
    /* Only a command that changed the model needs a flash commit; a GET_TIME
     * poll, a sync or a subscribe must not wear NVS. */
    medtrum_status_t was_status = mt->patch.status;
    medtrum_delivery_t was_delivery = mt->patch.delivery;
    int got = medtrum_patch_handle(&mt->patch, mt->req.command, mt->req.sequence, mt->req.content, mt->req.content_len, frags,
                                   MEDTRUM_FRAGS_MAX);
    if (got < 0) {
        ESP_LOGW(TAG, "unhandled command %u", mt->req.command);
        return false;
    }
    *count = got;
    if (memcmp(&was_status, &mt->patch.status, sizeof was_status) != 0 ||
        memcmp(&was_delivery, &mt->patch.delivery, sizeof was_delivery) != 0) {
        save_state();
    }
    return true;
}

/* ---- the run loop ------------------------------------------------------- */

static void medtrum_task(void *arg)
{
    bool stop = false;
    while (!stop) {
        medtrum_ev_t ev;
        bool got = io.next_event(io.ctx, &ev, 1000);
        /* Collect the replies and the status payload under the lock, then send
         * them after it has been released: the web server takes the same lock,
         * and a notification can wait for a radio buffer. */
        medtrum_frag_t frags[MEDTRUM_FRAGS_MAX];
        int count = 0;
        bool send_status = false;
        uint8_t status_payload[MEDTRUM_STATUS_MAX];
        size_t status_len = 0;
        LOCKED({
            medtrum_patch_tick(&mt->patch, now_ms(NULL));
            if (!got) {
                send_status = true;
            } else {
                switch (ev.type) {
                case MEDTRUM_EV_CONNECTED:
                    ESP_LOGI(TAG, "phone connected");
                    break;
                case MEDTRUM_EV_DISCONNECTED:
                    ESP_LOGI(TAG, "phone disconnected");
                    mt->patch.authenticated = false;
                    save_state();
                    break;
                case MEDTRUM_EV_WRITE:
                    send_status = on_write(ev.data, ev.len, frags, &count);
                    break;
                case MEDTRUM_EV_STOP:
                    stop = true;
                    break;
                default:
                    break;
                }
            }
            if (send_status) {
                status_len = medtrum_patch_notification(&mt->patch, status_payload, sizeof status_payload);
            }
        });
        for (int i = 0; i < count; i++) {
            io.notify(io.ctx, frags[i].data, frags[i].len);
        }
        if (status_len > 0) {
            ble_medtrum_notify_status(NULL, status_payload, status_len);
        }
        /* After the phone has its answer: what the commands changed, at most
         * every FLUSH_MS, and the tick's drift (reservoir, bolus and basal
         * progress) at most once a minute, so a hard reboot does not restore a
         * reservoir the patch no longer has. */
        flush_state(false);
    }
    vTaskDelete(NULL);
}

void medtrum_app_start(void)
{
    mt = calloc(1, sizeof *mt);
    if (!mt) {
        ESP_LOGE(TAG, "no memory for the Medtrum base");
        abort();
    }
    log_storage = heap_caps_calloc(MEDTRUM_LOG_CAP, sizeof *log_storage, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (log_storage != NULL) {
        ESP_LOGI(TAG, "record log: %u records in PSRAM", (unsigned)MEDTRUM_LOG_CAP);
    } else {
        ESP_LOGW(TAG, "no PSRAM: the record log keeps only the newest %u records", (unsigned)MEDTRUM_LOG_SMALL);
    }
    mu = xSemaphoreCreateMutex();
    flush_mu = xSemaphoreCreateMutex();
    medtrum_request_init(&mt->req);

    medtrum_saved_t st;
    size_t len = store_load_medtrum(&st);
    /* An older layout still names the base: keep its serial and model, so the
     * app keeps its pairing, and start a fresh patch. */
    bool known = len >= offsetof(medtrum_saved_t, status) && st.magic == MEDTRUM_STATE_MAGIC;
    bool have = known && len == sizeof st && medtrum_app_state_valid(&st);
    uint8_t sn[4] = MEDTRUM_DEFAULT_SN;
    if (known) {
        memcpy(sn, st.sn, 4);
    }
    if (known && !have) {
        ESP_LOGW(TAG, "saved Medtrum state is version %u, this firmware keeps %u: same base, a fresh patch",
                 (unsigned)st.version, (unsigned)MEDTRUM_STATE_VERSION);
    }
    medtrum_patch_init(&mt->patch, sn);
    attach_log();
    mt->patch.device_type = 80;
    mt->patch.sw_version[0] = 12;
    mt->patch.sw_version[1] = 1;
    mt->patch.sw_version[2] = 3;
    if (have) {
        mt->patch.device_type = st.device_type;
        memcpy(mt->patch.sw_version, st.sw_version, 3);
        mt->patch.status = st.status;
        mt->patch.delivery = st.delivery;
        mt->patch.delivery.last_ms = INT64_MIN; /* the wall clock restarted */
        /* The log's saved tail, if it is this patch's. Older records are gone:
         * reading one answers "no record". */
        if (store_load_medtrum_log(&mt->log_buf) && mt->log_buf.count > 0 &&
            mt->log_buf.patch_id == (uint16_t)(mt->patch.delivery.patch_id[0] | (mt->patch.delivery.patch_id[1] << 8))) {
            medtrum_log_restore(&mt->patch, mt->log_buf.patch_id, mt->log_buf.first_seq, mt->log_buf.recs, mt->log_buf.count);
            ESP_LOGI(TAG, "record log: #%u-#%u restored", (unsigned)medtrum_log_oldest(&mt->patch),
                     (unsigned)medtrum_log_newest(&mt->patch));
        }
    } else {
        if (known) {
            mt->patch.device_type = st.device_type;
            memcpy(mt->patch.sw_version, st.sw_version, 3);
        }
        medtrum_patch_set_state(&mt->patch, MEDTRUM_STATE_FILLED);
        medtrum_patch_set_reservoir(&mt->patch, (uint16_t)(MEDTRUM_DEFAULT_UNITS * 20));
        medtrum_patch_set_battery(&mt->patch, 5901296); /* 5.97 V / 2.81 V */
        save_state();
    }
    if (mt->patch.delivery.patch_id[0] == 0 && mt->patch.delivery.patch_id[1] == 0 && mt->patch.delivery.patch_id[2] == 0 &&
        mt->patch.delivery.patch_id[3] == 0) {
        assign_patch_id();
        save_state();
    }
    saved_status = mt->patch.status;
    saved_delivery = mt->patch.delivery;
    saved_at_ms = now_ms(NULL);
    saved_log_newest = medtrum_log_newest(&mt->patch);
    saved_log_patch = mt->patch.log.patch_id;

    uint8_t adv[4];
    medtrum_serial_advert_bytes(mt->patch.sn, adv);
    ESP_LOGW(TAG, "simulating a Medtrum %s, serial %02X%02X%02X%02X (advertises %02X%02X%02X%02X). "
                  "TEST EQUIPMENT: delivers nothing.",
             medtrum_serial_model(mt->patch.sn), mt->patch.sn[0], mt->patch.sn[1], mt->patch.sn[2], mt->patch.sn[3], adv[0], adv[1],
             adv[2], adv[3]);
    advertise_now();
    xTaskCreatePinnedToCore(medtrum_task, "medtrum", 12288, NULL, 5, NULL, tskNO_AFFINITY);
}

/* ---- the panel ---------------------------------------------------------- */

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
        return false;
    }
    *out = v;
    return true;
}

/* The number after "key", as a float: the reservoir is set in 0.05 U steps. */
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

void medtrum_app_display_status(sim_status_t *s)
{
    if (!mt) {
        return;
    }
    snprintf(s->name, sizeof s->name, "Medtrum");
    s->connected = ble_medtrum_connected();
    if (mu == NULL) {
        snprintf(s->state, sizeof s->state, "starting");
        return;
    }
    uint8_t state;
    unsigned reservoir;
    LOCKED({
        state = mt->patch.status.state;
        reservoir = mt->patch.status.reservoir;
    });
    const char *w = NULL;
    switch (state) {
    case MEDTRUM_STATE_NONE:
    case MEDTRUM_STATE_IDLE: w = "no patch"; break;
    case MEDTRUM_STATE_FILLED: w = "filled"; break;
    case MEDTRUM_STATE_PRIMING: w = "priming"; break;
    case MEDTRUM_STATE_PRIMED: w = "primed"; break;
    case MEDTRUM_STATE_EJECTING:
    case MEDTRUM_STATE_EJECTED: w = "ejected"; break;
    case MEDTRUM_STATE_ACTIVE:
    case MEDTRUM_STATE_ACTIVE_ALT: w = NULL; break;
    case MEDTRUM_STATE_OCCLUSION: w = "occlusion"; break;
    case MEDTRUM_STATE_EXPIRED: w = "expired"; break;
    case MEDTRUM_STATE_RESERVOIR_EMPTY: w = "empty"; break;
    case MEDTRUM_STATE_PATCH_FAULT:
    case MEDTRUM_STATE_PATCH_FAULT2:
    case MEDTRUM_STATE_BASE_FAULT: w = "fault"; break;
    case MEDTRUM_STATE_BATTERY_OUT: w = "battery out"; break;
    case MEDTRUM_STATE_STOPPED: w = "stopped"; break;
    default:
        if (state >= MEDTRUM_STATE_LOW_BG_SUSPENDED && state <= MEDTRUM_STATE_PAUSED) {
            w = "suspended";
        } else {
            snprintf(s->state, sizeof s->state, "state %u", state);
            return;
        }
    }
    if (w) {
        snprintf(s->state, sizeof s->state, "%s", w);
    } else {
        unsigned h = reservoir * 5; /* pulses of 0.05 U */
        snprintf(s->state, sizeof s->state, "%u.%02uU left", h / 100, h % 100);
    }
}

size_t medtrum_app_status_json(char *out, size_t cap)
{
    if (!mt) {
        return 0;
    }
    if (mu == NULL) {
        return 0; /* the app has not started; no lock to take */
    }
    size_t n;
    LOCKED({
        uint16_t id = (uint16_t)(mt->patch.delivery.patch_id[0] | (mt->patch.delivery.patch_id[1] << 8));
        n = (size_t)snprintf(out, cap,
                             "{\"serial\":\"%02X%02X%02X%02X\",\"model\":\"%s\",\"state\":%u,"
                             "\"reservoir\":%.2f,\"battery\":%.2f,\"patchTime\":%u,\"patchId\":\"%04X\","
                             "\"prime\":%u,\"connected\":%s}",
                             mt->patch.sn[0], mt->patch.sn[1], mt->patch.sn[2], mt->patch.sn[3], medtrum_serial_model(mt->patch.sn),
                             (unsigned)mt->patch.status.state, mt->patch.status.reservoir * 0.05,
                             (double)(mt->patch.status.battery >> 12) / 512.0, (unsigned)mt->patch.delivery.patch_time, id,
                             (unsigned)mt->patch.status.prime_progress,
                             ble_medtrum_connected() ? "true" : "false");
    });
    return n < cap ? n : 0;
}

/* ---- the record log for the panel (GET /patch/log) ---------------------- */

#define LOG_JSON_MAX 200 /* records per answer; the page asks for older ones by `before` */

typedef struct {
    uint16_t seq;
    medtrum_rec_t r;
} log_row_t;

/* One record as JSON, its fields named as the app's parser names them.
 * Amounts are units (0.05 U pulses), rates U/h, times Medtrum seconds. */
static int record_json(char *out, size_t cap, const log_row_t *row)
{
    const medtrum_rec_t *r = &row->r;
    int n = snprintf(out, cap, "{\"seq\":%u,\"type\":%u", (unsigned)row->seq, (unsigned)r->type);
    switch (r->type) {
    case MEDTRUM_REC_BASAL:
        n += snprintf(out + n, cap - (size_t)n,
                      ",\"basalType\":%u,\"start\":%u,\"end\":%u,\"reason\":%u,\"rate\":%.2f,\"delivered\":%.2f}",
                      (unsigned)r->a, (unsigned)r->t0, (unsigned)r->t1, (unsigned)r->b, r->v0 * 0.05, r->v1 * 0.05);
        break;
    case MEDTRUM_REC_BOLUS:
        n += snprintf(out + n, cap - (size_t)n,
                      ",\"bolusType\":%u,\"cause\":%u,\"start\":%u,\"requested\":%.2f,\"delivered\":%.2f}",
                      (unsigned)r->a, (unsigned)r->b, (unsigned)r->t0, r->v0 * 0.05, r->v1 * 0.05);
        break;
    case MEDTRUM_REC_ALARM:
    case MEDTRUM_REC_AUTO3:
        n += snprintf(out + n, cap - (size_t)n, ",\"at\":%u,\"code\":%u}", (unsigned)r->t1, (unsigned)r->v0);
        break;
    case MEDTRUM_REC_TIME_SYNC:
        n += snprintf(out + n, cap - (size_t)n, ",\"before\":%u,\"after\":%u}", (unsigned)r->t0, (unsigned)r->t1);
        break;
    default:
        n += snprintf(out + n, cap - (size_t)n, "}");
        break;
    }
    return n;
}

bool medtrum_app_log_json(uint16_t before, int max, void (*emit)(void *ctx, const char *s, size_t n), void *ctx)
{
    if (!mt) {
        return false;
    }
    if (mu == NULL) {
        return false;
    }
    if (max <= 0 || max > LOG_JSON_MAX) {
        max = LOG_JSON_MAX;
    }
    /* Copy under the lock, format outside it: the radio task takes the same lock. */
    log_row_t *rows = malloc((size_t)max * sizeof *rows);
    medtrum_read_t *reads = malloc(MEDTRUM_READS_CAP * sizeof *reads);
    if (!rows || !reads) {
        free(rows);
        free(reads);
        return false;
    }
    int nrows = 0, nreads = 0;
    uint16_t newest, oldest, patch_id;
    uint32_t patch_time, reads_total;
    LOCKED({
        newest = medtrum_log_newest(&mt->patch);
        oldest = medtrum_log_oldest(&mt->patch);
        patch_id = mt->patch.log.patch_id;
        patch_time = mt->patch.delivery.patch_time;
        reads_total = mt->patch.reads.total;
        uint16_t from = before != 0 && before <= newest ? (uint16_t)(before - 1) : newest;
        for (uint16_t q = from; newest != 0 && q >= oldest && q != 0 && nrows < max; q--) {
            rows[nrows].seq = q;
            rows[nrows].r = *medtrum_log_get(&mt->patch, q);
            nrows++;
        }
        const medtrum_read_t *rd;
        while (nreads < MEDTRUM_READS_CAP && (rd = medtrum_reads_get(&mt->patch, (uint16_t)nreads)) != NULL) {
            reads[nreads++] = *rd;
        }
    });

    char buf[256];
    int n = snprintf(buf, sizeof buf,
                     "{\"patchId\":\"%04X\",\"newest\":%u,\"oldest\":%u,\"patchTime\":%u,\"readsTotal\":%u,"
                     "\"noRecordCode\":%u,\"records\":[",
                     patch_id, (unsigned)newest, (unsigned)oldest, (unsigned)patch_time, (unsigned)reads_total,
                     (unsigned)MEDTRUM_RESPONSE_NO_RECORD);
    emit(ctx, buf, (size_t)n);
    for (int i = 0; i < nrows; i++) {
        n = 0;
        if (i > 0) {
            buf[n++] = ',';
        }
        n += record_json(buf + n, sizeof buf - (size_t)n, &rows[i]);
        emit(ctx, buf, (size_t)n);
    }
    emit(ctx, "],\"reads\":[", 11);
    for (int i = 0; i < nreads; i++) {
        const medtrum_read_t *rd = &reads[i];
        /* A no-record answer is the simulator's guess at a real patch's. */
        n = snprintf(buf, sizeof buf,
                     "%s{\"at\":%u,\"index\":%u,\"patchId\":\"%04X\",\"code\":%u,\"type\":%u,\"unverified\":%s}",
                     i > 0 ? "," : "", (unsigned)rd->patch_time, (unsigned)rd->index, rd->patch_id,
                     (unsigned)rd->response_code, (unsigned)rd->type,
                     rd->response_code == MEDTRUM_RESPONSE_NO_RECORD ? "true" : "false");
        emit(ctx, buf, (size_t)n);
    }
    emit(ctx, "]}", 2);
    free(rows);
    free(reads);
    return true;
}

/* {"command": "medtrumSetSerial", "sn": "4A12D828"}, "medtrumSetModel" {units:
 * 200|300}, "medtrumSetReservoir" {units}, "medtrumSetState" {state},
 * "medtrumSetFault" {state}, "medtrumReset". Returns NULL, or what was wrong. */
const char *medtrum_app_command(const char *body)
{
    if (!mt) {
        return "the board is not a Medtrum base";
    }
    if (mu == NULL) {
        return "the Medtrum base is not running";
    }
    char cmd[32], hex[16];
    long v;
    if (!json_str(body, "command", cmd, sizeof cmd)) {
        return "want {\"command\": ...}";
    }
    if (strcmp(cmd, "medtrumSetSerial") == 0) {
        uint8_t sn[4];
        if (!json_str(body, "sn", hex, sizeof hex) || !medtrum_serial_parse(hex, sn)) {
            return "sn is 8 hex digits, e.g. \"4A12D828\"";
        }
        /* The app derives the model from this serial and refuses a base it
         * cannot read one from, so refuse it here rather than let the phone say
         * "Incorrect serial number received" after a scan. */
        if (!medtrum_serial_valid(sn)) {
            return "that serial does not validate in the app: 4A12D828 (200U) or 52DF1614 (300U)";
        }
        LOCKED({
            memcpy(mt->patch.sn, sn, 4);
            mt->patch.authenticated = false;
            save_state();
            advertise_now();
        });
    } else if (strcmp(cmd, "medtrumNewSerial") == 0) {
        /* A fresh serial in the model the current one names. A different serial
         * is a different base to the app, which is how a test makes it forget:
         * the pairing it holds no longer matches what the advertisement says. */
        uint8_t sn[4];
        bool ok = false;
        LOCKED(ok = medtrum_serial_generate(esp_random(), mt->patch.sn, sn));
        if (!ok) {
            return "cannot make a new serial from this one";
        }
        LOCKED({
            memcpy(mt->patch.sn, sn, 4);
            mt->patch.authenticated = false;
            save_state();
            advertise_now();
        });
        ESP_LOGW(TAG, "new base serial %02X%02X%02X%02X (%s)", sn[0], sn[1], sn[2], sn[3],
                 medtrum_serial_model(sn));
    } else if (strcmp(cmd, "medtrumSetModel") == 0) {
        if (!json_number(body, "units", &v) || (v != 200 && v != 300)) {
            return "units is 200 or 300";
        }
        uint8_t sn[4] = {0x4A, 0x12, 0xD8, 0x28};
        if (v == 300) {
            sn[0] = 0x52;
            sn[1] = 0xDF;
            sn[2] = 0x16;
            sn[3] = 0x14;
        }
        LOCKED({
            memcpy(mt->patch.sn, sn, 4);
            mt->patch.authenticated = false;
            save_state();
            advertise_now();
        });
    } else if (strcmp(cmd, "medtrumSetReservoir") == 0) {
        double units;
        if (!json_double(body, "units", &units) || units < 0 || units > 300) {
            return "units is 0 to 300";
        }
        LOCKED({
            /* One pulse is 0.05 U; round 186.8 to 3736 pulses. */
            medtrum_patch_set_reservoir(&mt->patch, (uint16_t)lround(units / 0.05));
            save_state();
        });
    } else if (strcmp(cmd, "medtrumSetState") == 0) {
        if (!json_number(body, "state", &v) || v < 0 || v > 255) {
            return "state is 0 to 255";
        }
        LOCKED({
            medtrum_patch_set_state(&mt->patch, (uint8_t)v);
            save_state();
        });
    } else if (strcmp(cmd, "medtrumSetFault") == 0) {
        if (!json_number(body, "state", &v) || v < 0 || v > 255) {
            return "state is 0 to 255";
        }
        LOCKED({
            medtrum_patch_set_fault(&mt->patch, (uint8_t)v);
            save_state();
        });
    } else if (strcmp(cmd, "medtrumReset") == 0) {
        LOCKED({
            uint8_t sn[4];
            memcpy(sn, mt->patch.sn, 4);
            medtrum_patch_init(&mt->patch, sn);
            attach_log();
            mt->patch.device_type = 80;
            mt->patch.sw_version[0] = 12;
            mt->patch.sw_version[1] = 1;
            mt->patch.sw_version[2] = 3;
            /* A new patch starts idle, as one fresh from its box: the panel's
             * state control moves it on to filled before the app can prime. */
            medtrum_patch_set_state(&mt->patch, MEDTRUM_STATE_IDLE);
            medtrum_patch_set_reservoir(&mt->patch, (uint16_t)(MEDTRUM_DEFAULT_UNITS * 20));
            medtrum_patch_set_battery(&mt->patch, 5901296);
            assign_patch_id();
            save_state();
        });
    } else {
        return "unknown Medtrum command";
    }
    return NULL;
}
