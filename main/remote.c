/*
 * Remote access over Wi-Fi, for developers: the log and new firmware.
 *
 *   GET  /log?since=N  the log, from byte N of everything logged since boot
 *                      (the last CONFIG_ESPSIM_LOG_KB KB are kept: 32,
 *                      16 on the ESP32-C3). The X-Log-Next header is
 *                      the N for the next call; a smaller one than sent means
 *                      the board restarted.
 *   GET  /ypsohistory  the YpsoPump's event log, newest first.
 *   POST /ota          a firmware image (build/esp_sim_dash.bin) as the body:
 *                      written to the other app slot, checked, booted. A new
 *                      image that does not stay up for a minute is rolled
 *                      back by the bootloader.
 *
 * Like the rest of the panel, anyone on the same network can use these: the
 * board is test equipment and delivers nothing.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_debug_helpers.h"
#include "esp_private/panic_internal.h"
#include "sdkconfig.h"
#if CONFIG_IDF_TARGET_ARCH_XTENSA
#include "esp_cpu_utils.h"
#include "xtensa_context.h"
#else
#include "riscv/rvruntime-frames.h"
#endif
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "remote";

/* ---- the log ring ----------------------------------------------------------------------- */

#ifndef CONFIG_ESPSIM_LOG_KB
#define CONFIG_ESPSIM_LOG_KB 32 /* an sdkconfig from before the option: as it was */
#endif
#define RING (CONFIG_ESPSIM_LOG_KB * 1024)
static char ring[RING];
static uint32_t total; /* bytes ever logged since boot */
static portMUX_TYPE ring_mux = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t original;

static int tee(const char *fmt, va_list ap)
{
    char line[256];
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(line, sizeof line, fmt, copy);
    va_end(copy);
    if (n > 0) {
        if (n >= (int)sizeof line) {
            n = sizeof line - 1;
        }
        portENTER_CRITICAL(&ring_mux);
        for (int i = 0; i < n; i++) {
            ring[(total + i) % RING] = line[i];
        }
        total += (uint32_t)n;
        portEXIT_CRITICAL(&ring_mux);
    }
    return original ? original(fmt, ap) : n;
}

void remote_log_init(void)
{
    original = esp_log_set_vprintf(tee);
}

/* ---- what a crash leaves for the next boot ----------------------------------------------
 *
 * A panic prints its reason and backtrace on the serial port only, and the
 * log ring above starts over with the restart: a board on Wi-Fi alone kept
 * nothing but "restarted: reason 4" (bench 2026-12-10). So the panic handler
 * is wrapped (-Wl,--wrap=esp_panic_handler, main/CMakeLists.txt) to keep the
 * reason, the task, the backtrace and the log's last lines in RTC memory,
 * which a panic's restart leaves alone; the next boot logs them. Decode the
 * backtrace against that firmware's ELF:
 *   xtensa-esp32s3-elf-addr2line -pfiaC -e build/esp_sim_dash.elf 0x... 0x... */
#define CRASH_MAGIC 0x43725368u
#define CRASH_DEPTH 24
#define CRASH_TAIL 2048
typedef struct {
    uint32_t magic;
    int core, depth;
    uint32_t pc[CRASH_DEPTH];
    char what[160]; /* reason: description (abort details) */
    char task[16];
    uint32_t tail_len;
    char tail[CRASH_TAIL];
} crash_t;
static RTC_NOINIT_ATTR crash_t crash;

static void IRAM_ATTR crash_add(size_t *at, const char *s)
{
    for (; s && *s && *at < sizeof crash.what - 1; s++) {
        crash.what[(*at)++] = *s;
    }
    crash.what[*at] = 0;
}

void __real_esp_panic_handler(panic_info_t *info);

void IRAM_ATTR __wrap_esp_panic_handler(panic_info_t *info)
{
    size_t at = 0;
    crash.core = info->core;
    crash_add(&at, info->reason);
    if (info->description) {
        crash_add(&at, ": ");
        crash_add(&at, info->description);
    }
    if (g_panic_abort && g_panic_abort_details) {
        crash_add(&at, " (");
        crash_add(&at, g_panic_abort_details);
        crash_add(&at, ")");
    }
    const char *t = pcTaskGetName(NULL);
    size_t k = 0;
    for (; t && t[k] && k < sizeof crash.task - 1; k++) {
        crash.task[k] = t[k];
    }
    crash.task[k] = 0;
    crash.depth = 0;
#if CONFIG_IDF_TARGET_ARCH_XTENSA
    const XtExcFrame *xf = info->frame;
    if (xf) {
        esp_backtrace_frame_t f = {.pc = xf->pc, .sp = xf->a1, .next_pc = xf->a0, .exc_frame = (void *)xf};
        crash.pc[crash.depth++] = esp_cpu_process_stack_pc(f.pc);
        while (crash.depth < CRASH_DEPTH && f.next_pc && esp_stack_ptr_is_sane(f.sp) &&
               esp_backtrace_get_next_frame(&f)) {
            crash.pc[crash.depth++] = esp_cpu_process_stack_pc(f.pc);
        }
    }
#else
    /* RISC-V (the C3) keeps no frame chain to walk without eh_frame: the
     * faulting PC and its return address only. */
    const RvExcFrame *rf = info->frame;
    if (rf) {
        crash.pc[crash.depth++] = rf->mepc;
        crash.pc[crash.depth++] = rf->ra;
    }
#endif
    /* The log's last lines (the ring is intact; its lock is not taken here). */
    uint32_t end = total, n = end < CRASH_TAIL ? end : CRASH_TAIL;
    for (uint32_t i = 0; i < n; i++) {
        crash.tail[i] = ring[(end - n + i) % RING];
    }
    crash.tail_len = n;
    crash.magic = CRASH_MAGIC;
    __real_esp_panic_handler(info);
}

/* At boot: what the last crash left, into the log, once. */
static void crash_report(void)
{
    if (crash.magic != CRASH_MAGIC) {
        return;
    }
    crash.magic = 0;
    if (esp_reset_reason() != ESP_RST_PANIC) {
        return; /* left from an older crash, then a power cut or a reset */
    }
    crash.what[sizeof crash.what - 1] = 0;
    crash.task[sizeof crash.task - 1] = 0;
    ESP_LOGE(TAG, "the last restart was a crash on core %d in task %s: %s", crash.core, crash.task, crash.what);
    char bt[CRASH_DEPTH * 11 + 1];
    size_t at = 0;
    for (int i = 0; i < crash.depth && i < CRASH_DEPTH; i++) {
        at += (size_t)snprintf(bt + at, sizeof bt - at, " 0x%08lx", (unsigned long)crash.pc[i]);
    }
    bt[at] = 0;
    ESP_LOGE(TAG, "crash backtrace:%s", bt);
    ESP_LOGE(TAG, "the log's last lines before it:");
    uint32_t n = crash.tail_len < CRASH_TAIL ? crash.tail_len : CRASH_TAIL;
    uint32_t i = 0;
    while (i < n && crash.tail[i] != '\n') {
        i++; /* from the first whole line */
    }
    while (i < n) {
        uint32_t j = i + 1;
        while (j < n && crash.tail[j] != '\n') {
            j++;
        }
        if (j > i + 1) {
            ESP_LOGE(TAG, "| %.*s", (int)(j - i - 1), crash.tail + i + 1);
        }
        i = j;
    }
}

static esp_err_t get_log(httpd_req_t *req)
{
    uint32_t since = 0;
    char q[32], v[16];
    if (httpd_req_get_url_query_str(req, q, sizeof q) == ESP_OK &&
        httpd_query_key_value(q, "since", v, sizeof v) == ESP_OK) {
        since = (uint32_t)strtoul(v, NULL, 10);
    }
    portENTER_CRITICAL(&ring_mux);
    uint32_t end = total;
    portEXIT_CRITICAL(&ring_mux);
    uint32_t from = since > end ? 0 : since; /* a restart: from the oldest kept */
    if (end - from > RING) {
        from = end - RING;
    }
    char next[16];
    snprintf(next, sizeof next, "%lu", (unsigned long)end);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "X-Log-Next", next);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    /* In small pieces: no buffer the size of the log to spare. Lines logged meanwhile may
     * overwrite the oldest part; that much is lost, nothing else. */
    char piece[512];
    for (uint32_t at = from; at < end;) {
        uint32_t k = end - at < sizeof piece ? end - at : sizeof piece;
        portENTER_CRITICAL(&ring_mux);
        for (uint32_t i = 0; i < k; i++) {
            piece[i] = ring[(at + i) % RING];
        }
        portEXIT_CRITICAL(&ring_mux);
        if (httpd_resp_send_chunk(req, piece, (ssize_t)k) != ESP_OK) {
            return ESP_FAIL;
        }
        at += k;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* GET /ypsohistory: the YpsoPump's event log, newest first. */
static esp_err_t get_history(httpd_req_t *req)
{
    char *buf = malloc(4096);
    if (!buf) {
        return httpd_resp_send_500(req);
    }
    size_t n = store_load_pump() == 1 ? ypso_app_history_text(buf, 4096, 45) : (size_t)snprintf(buf, 4096, "no YpsoPump\n");
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t r = httpd_resp_send(req, buf, (ssize_t)n);
    free(buf);
    return r;
}

/* ---- firmware over Wi-Fi ------------------------------------------------------------------ */

static esp_err_t post_ota(httpd_req_t *req)
{
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                            "no second app slot: flash once over USB with the OTA partition table\n");
        return ESP_OK;
    }
    if (req->content_len < 1024 || req->content_len > part->size) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "send build/esp_sim_dash.bin as the body\n");
        return ESP_OK;
    }
    ESP_LOGW(TAG, "new firmware over Wi-Fi: %u bytes into %s", (unsigned)req->content_len, part->label);
    esp_ota_handle_t h;
    esp_err_t err = esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &h);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
        return ESP_OK;
    }
    char *buf = malloc(4096);
    if (!buf) {
        esp_ota_abort(h);
        return httpd_resp_send_500(req);
    }
    size_t got = 0;
    int retries = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, buf, req->content_len - got < 4096 ? req->content_len - got : 4096);
        if (r == HTTPD_SOCK_ERR_TIMEOUT && ++retries < 5) {
            continue;
        }
        if (r <= 0) {
            err = ESP_FAIL;
            break;
        }
        retries = 0;
        err = esp_ota_write(h, buf, (size_t)r);
        if (err != ESP_OK) {
            break;
        }
        got += (size_t)r;
    }
    free(buf);
    if (err != ESP_OK) {
        esp_ota_abort(h);
        ESP_LOGE(TAG, "firmware upload failed after %u bytes: %s", (unsigned)got, esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "upload failed\n");
        return ESP_OK;
    }
    err = esp_ota_end(h); /* checks the image */
    if (err == ESP_OK) {
        err = esp_ota_set_boot_partition(part);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "firmware refused: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, esp_err_to_name(err));
        return ESP_OK;
    }
    ESP_LOGW(TAG, "firmware written to %s: restarting into it", part->label);
    httpd_resp_sendstr(req, "ok: restarting into the new firmware (rolled back if it does not stay up a minute)\n");
    panel_restart_soon();
    return ESP_OK;
}

/* A new image proves itself by running a minute; until then the bootloader
 * rolls it back on the next restart. */
static void prove(void *arg)
{
    if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
        ESP_LOGI(TAG, "this firmware stayed up a minute: kept");
    }
}

void remote_start(httpd_handle_t server)
{
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    const esp_app_desc_t *d = esp_app_get_description();
    ESP_LOGI(TAG, "firmware %s (%s %s) in %s; log at /log, new firmware at /ota", d->version, d->date, d->time,
             run ? run->label : "?");
    nvs_stats_t ns;
    if (nvs_get_stats(NULL, &ns) == ESP_OK) {
        ESP_LOGI(TAG, "saved settings: %u of %u entries used (%u free)", (unsigned)ns.used_entries,
                 (unsigned)ns.total_entries, (unsigned)ns.free_entries);
    }
    ESP_LOGI(TAG, "restarted: reason %d", (int)esp_reset_reason());
    crash_report();
    if (run && esp_ota_get_state_partition(run, &state) == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGW(TAG, "new firmware on trial: kept if it stays up a minute");
        const esp_timer_create_args_t t = {.callback = prove, .name = "prove"};
        esp_timer_handle_t timer;
        if (esp_timer_create(&t, &timer) == ESP_OK) {
            esp_timer_start_once(timer, 60 * 1000000LL);
        }
    }
    const httpd_uri_t routes[] = {
        {.uri = "/log", .method = HTTP_GET, .handler = get_log},
        {.uri = "/ota", .method = HTTP_POST, .handler = post_ota},
        {.uri = "/ypsohistory", .method = HTTP_GET, .handler = get_history},
    };
    for (size_t i = 0; i < sizeof routes / sizeof routes[0]; i++) {
        httpd_register_uri_handler(server, &routes[i]);
    }
}
