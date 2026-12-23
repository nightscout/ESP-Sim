/*
 * ESP-Sim: an Omnipod DASH pod simulator on the ESP32-S3 or ESP32-C3,
 * ported from the Go simulator (github.com/jeremybarnum/pod, from LoopKit/pod).
 *
 * TEST EQUIPMENT ONLY: it delivers no insulin, and what it reports is made
 * up. Never use it, or an app paired to it, for therapy.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "app.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "esp-sim";

/* Made when the board is a pod, and only then: as any other pump the board
 * keeps this memory. */
static dash_pod_t *pod;
static dash_state_t restored;
static SemaphoreHandle_t pod_mu;

static int64_t now_ms(void *ctx)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static void lock(void *ctx)
{
    xSemaphoreTake(pod_mu, portMAX_DELAY);
}

static void unlock(void *ctx)
{
    xSemaphoreGive(pod_mu);
}

static void crash(void *ctx)
{
    ESP_LOGW(TAG, "rebooting, as the control panel asked");
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_restart();
}

static const dash_io_t io = {
    .next_event = ble_next_event,
    .notify_cmd = ble_notify_cmd,
    .notify_data = ble_notify_data,
    .disconnect = ble_disconnect,
    .advertise = ble_advertise,
    .now_ms = now_ms,
    .save = store_save_state,
    .lock = lock,
    .unlock = unlock,
    .crash = crash,
};

/* The firmware's build time, as a last resort for the clock. */
static time_t build_time(void)
{
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    char mon[4] = {0};
    struct tm tm = {0};
    memcpy(mon, __DATE__, 3);
    tm.tm_mon = (int)((strstr(months, mon) - months) / 3);
    tm.tm_mday = atoi(__DATE__ + 4);
    tm.tm_year = atoi(__DATE__ + 7) - 1900;
    tm.tm_hour = atoi(__TIME__);
    tm.tm_min = atoi(__TIME__ + 3);
    tm.tm_sec = atoi(__TIME__ + 6);
    return mktime(&tm);
}

/* Without a network the clock starts at 1970. Pick up from the newest time
 * saved (losing only the time the board was off) until NTP sets it. Never an
 * older one: a clock that goes back puts the pump's history in the future,
 * and an app then refuses the whole history. */
static void set_clock(bool have_state)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    if (tv.tv_sec > 1700000000) {
        return;
    }
    time_t t = build_time();
    if (have_state && restored.saved_ms / 1000 > t) {
        t = (time_t)(restored.saved_ms / 1000);
    }
    int64_t saved;
    if (store_load_clock(&saved) && saved > t) {
        t = (time_t)saved;
    }
    tv.tv_sec = t;
    tv.tv_usec = 0;
    settimeofday(&tv, NULL);
    ESP_LOGW(TAG, "no network time yet: the clock picks up from its last save");
}

/* Saves the time every 5 minutes, for set_clock after a power cut. */
static void clock_task(void *arg)
{
    for (;;) {
        time_t now = time(NULL);
        if (now > 1700000000) {
            store_save_clock(now);
        }
        /* The ESP32-C3 has no PSRAM: the low-water mark says how close it came */
        ESP_LOGI(TAG, "heap: %u bytes free, %u at the lowest since boot",
                 (unsigned)esp_get_free_heap_size(), (unsigned)esp_get_minimum_free_heap_size());
        vTaskDelay(pdMS_TO_TICKS(5 * 60 * 1000));
    }
}

const dash_state_t *pod_state(void)
{
    return pod ? &pod->st : NULL;
}

/* The panel's pump switch, to a pod of this type: a new pod when the type
 * changes, or always with always_new. A board that is not a pod now changes
 * the pod it saved, which the next boot loads. */
void pod_select_type(dash_pod_type_t type, bool always_new)
{
    if (pod) {
        if (always_new || type != pod->st.pod_type) {
            dash_pod_set_type(pod, type);
        }
        return;
    }
    dash_state_t *st = malloc(sizeof *st);
    if (!st) {
        return;
    }
    if (always_new || !store_load_state(st) || !dash_state_valid(st) || st->pod_type != type) {
        dash_state_fresh(st, now_ms(NULL), type);
        store_save_state(NULL, st);
        ESP_LOGI(TAG, "a new %s pod for the next boot", type == DASH_POD_O5 ? "Omnipod 5" : "DASH");
    }
    free(st);
}

/* Units from pulses of 0.05 U, as "120.50U" */
static void units(char *out, size_t cap, unsigned pulses, const char *after)
{
    unsigned h = pulses * 5;
    snprintf(out, cap, "%u.%02uU%s", h / 100, h % 100, after);
}

void pod_display_status(sim_status_t *s)
{
    if (!pod) {
        return;
    }
    xSemaphoreTake(pod_mu, portMAX_DELAY);
    uint8_t type = pod->st.pod_type, fault = pod->st.fault;
    bool paired = pod->st.paired;
    int8_t progress = pod->st.progress;
    unsigned reservoir = pod->st.reservoir;
    xSemaphoreGive(pod_mu);

    snprintf(s->name, sizeof s->name, "%s", type == DASH_POD_O5 ? "O5" : "DASH");
    s->connected = ble_connected();
    if (progress == DASH_PROGRESS_FAULT) {
        snprintf(s->state, sizeof s->state, "fault 0x%02X", fault);
    } else if (progress == DASH_PROGRESS_ACTIVATION_TIME_EXCEEDED) {
        snprintf(s->state, sizeof s->state, "expired");
    } else if (progress == DASH_PROGRESS_INACTIVE) {
        snprintf(s->state, sizeof s->state, "deactivated");
    } else if (!paired) {
        snprintf(s->state, sizeof s->state, "unpaired");
    } else if (progress < DASH_PROGRESS_PAIRING_COMPLETED) {
        snprintf(s->state, sizeof s->state, "pairing");
    } else if (progress == DASH_PROGRESS_PAIRING_COMPLETED) {
        snprintf(s->state, sizeof s->state, "paired");
    } else if (progress <= DASH_PROGRESS_PRIMING_COMPLETED) {
        snprintf(s->state, sizeof s->state, "priming");
    } else if (progress <= DASH_PROGRESS_INSERTING_CANNULA) {
        snprintf(s->state, sizeof s->state, "inserting");
    } else {
        units(s->state, sizeof s->state, reservoir, " left");
    }
}

static void pod_task(void *arg)
{
    dash_pod_run(pod);
    vTaskDelete(NULL);
}

void app_main(void)
{
    remote_log_init();
    ESP_LOGW(TAG, "ESP-Sim DASH pod simulator. TEST EQUIPMENT: delivers nothing; never use for therapy.");

    store_init();
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    char tz[64];
    setenv("TZ", store_load_tz(tz) ? tz : CONFIG_ESPSIM_TZ, 1);
    tzset();

    bool have = store_load_state(&restored);
    set_clock(have);
    pod_mu = xSemaphoreCreateMutex();
    uint8_t pump = store_load_pump();
    if (pump == PUMP_POD) {
        pod = calloc(1, sizeof *pod);
        if (!pod) {
            ESP_LOGE(TAG, "no memory for the pod");
            abort();
        }
        dash_pod_init(pod, &io, have ? &restored : NULL);
        if (have) {
            ESP_LOGI(TAG, "restored the %s pod: %s, progress %d, reservoir %.2f U",
                     pod->st.pod_type == DASH_POD_O5 ? "Omnipod 5" : "DASH", pod->st.paired ? "paired" : "not paired",
                     pod->st.progress, pod->st.reservoir * 0.05);
        } else {
            ESP_LOGI(TAG, "a new DASH pod: not paired, 150 U (the control panel switches it to Omnipod 5)");
            store_save_state(NULL, &pod->st);
        }
    }

    /* The pump: an Omnipod pod, a YpsoPump or a Medtrum base. One at a time;
     * the panel switches between them, with a restart. */
    if (pump == PUMP_YPSO) {
        ypso_app_start();
        char name[24];
        ypso_name(ypso_app_state(), name);
        /* Bluetooth from the address a real pump with this serial has, as an
         * app works it out (rockit binds a pump by it). Set before the
         * controller starts, which reads it then. */
        uint8_t mac[6];
        if (ypso_ble_address(ypso_app_state()->serial, mac)) {
            ESP_ERROR_CHECK(esp_iface_mac_addr_set(mac, ESP_MAC_BT));
        } else {
            ESP_LOGW(TAG, "serial %08u has no real pump's address: Bluetooth stays on the board's own",
                     (unsigned)ypso_app_state()->serial);
        }
        ble_start(PUMP_YPSO, ypso_app_state()->fw, name);
    } else if (pump == PUMP_TANDEM) {
        tandem_app_start();
        char name[24];
        tandem_name(tandem_app_state(), name);
        ble_start(PUMP_TANDEM, 0, name);
        tandem_app_advertise();
    } else {
        ble_start(pump, 0, NULL); /* the pod, or the Medtrum base */
    }
    cgm_app_start();
    if (pump == PUMP_MEDTRUM) {
        medtrum_app_start();
    }
    xTaskCreatePinnedToCore(clock_task, "clock", 3072, NULL, 2, NULL, tskNO_AFFINITY);
    panel_start(pod);
    if (pump == PUMP_POD) {
        xTaskCreatePinnedToCore(pod_task, "pod", 12288, NULL, 5, NULL, tskNO_AFFINITY);
    }
    display_start(pump);
}
