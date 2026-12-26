/*
 * Wi-Fi and the control panel: the Go simulator's page and JSON API
 * (GET /status, POST /command) served from the board, plus POST /wifi.
 *
 * With a saved network the board joins it (and takes the time from NTP);
 * without one, or while it cannot be joined (wifi_fallback.h), it runs its
 * own access point. Its password is CONFIG_ESPSIM_AP_PASSWORD, printed on the
 * serial console.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "captive.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "pages.h"
#include "wifi_fallback.h"

static const char *TAG = "panel";
static dash_pod_t *the_pod;
/* The pump the running apps started as, read once at boot. The NVS value
 * changes the moment the panel schedules a switch, a second before the board
 * restarts, and the app for the new mode is not running yet: gating the
 * per-pump routes on the NVS value would call into an app whose mutex is still
 * NULL. */
static uint8_t boot_pump;

extern const uint8_t panel_html_start[] asm("_binary_panel_html_gz_start");
extern const uint8_t panel_html_end[] asm("_binary_panel_html_gz_end");

/* ---- Wi-Fi ----------------------------------------------------------------- */

/* The network's time arrived (at first and about hourly). */
static void on_time_sync(struct timeval *tv)
{
    if (store_load_pump() == 1) {
        ypso_app_clock_changed();
    }
}


ESP_EVENT_DEFINE_BASE(PANEL_EVENT); /* the once-a-second tick */
static wifi_fallback_t fallback;
static bool ap_started;
static bool sta_joined;
static bool sntp_started;
static char sta_ssid[33]; /* the saved network, "" if none */
static wifi_config_t sta_cfg;

void panel_ap_credentials(char ssid[33], char pass[17])
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(ssid, 33, "%s-%02X%02X", CONFIG_ESPSIM_AP_SSID_PREFIX, mac[4], mac[5]);
    _Static_assert(sizeof CONFIG_ESPSIM_AP_PASSWORD >= 9 && sizeof CONFIG_ESPSIM_AP_PASSWORD <= 17,
                   "ESPSIM_AP_PASSWORD is 8 to 16 characters (WPA2)");
    snprintf(pass, 17, "%s", CONFIG_ESPSIM_AP_PASSWORD);
}

static bool wifi_ok(esp_err_t err, const char *what)
{
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi: %s: %s", what, esp_err_to_name(err));
    }
    return err == ESP_OK;
}

/* The access point alone, from a stopped radio: at boot, and when the station
 * gave up. */
static bool start_ap(void)
{
    char ssid[33], pass[17];
    panel_ap_credentials(ssid, pass);
    static wifi_config_t ap; /* the event loop's stack is small */
    memcpy(ap.ap.ssid, ssid, strlen(ssid));
    ap.ap.ssid_len = (uint8_t)strlen(ssid);
    memcpy(ap.ap.password, pass, strlen(pass));
    ap.ap.channel = 1;
    ap.ap.max_connection = 4;
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    if (!wifi_ok(esp_wifi_set_mode(WIFI_MODE_AP), "access point mode") ||
        !wifi_ok(esp_wifi_set_config(WIFI_IF_AP, &ap), "access point settings") ||
        !wifi_ok(esp_wifi_start(), "starting the access point")) {
        return false;
    }
    ap_started = true;
    dns_start();
    ESP_LOGW(TAG, "access point \"%s\", password \"%s\": control panel at http://192.168.4.1/, "
                  "Wi-Fi setup at http://192.168.4.1/setup", ssid, pass);
    return true;
}

/* The station on the saved network: alone (WIFI_MODE_STA) or beside the access
 * point (WIFI_MODE_APSTA). */
static bool set_station(wifi_mode_t mode)
{
    return wifi_ok(esp_wifi_set_mode(mode), "station mode") &&
           wifi_ok(esp_wifi_set_config(WIFI_IF_STA, &sta_cfg), "station settings");
}

static int phones_on_ap(void)
{
    static wifi_sta_list_t list; /* static for the stack, as above */
    return ap_started && esp_wifi_ap_get_sta_list(&list) == ESP_OK ? list.num : 0;
}

static void on_got_ip(const ip_event_got_ip_t *e)
{
    ESP_LOGW(TAG, "control panel at http://" IPSTR "/", IP2STR(&e->ip_info.ip));
    if (!sntp_started) {
        sntp_started = true;
        esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
        cfg.sync_cb = on_time_sync;
        esp_netif_sntp_init(&cfg);
    }
}

static void do_wifi(wifi_action_t action, int64_t now)
{
    switch (action) {
    case WIFI_DO_CONNECT:
        esp_wifi_connect();
        break;
    case WIFI_DO_START_AP:
        ESP_LOGW(TAG, "could not join \"%s\" in %d s: the access point instead", sta_ssid,
                 CONFIG_ESPSIM_WIFI_JOIN_TIMEOUT);
        wifi_ok(esp_wifi_stop(), "stopping the station");
        if (!start_ap()) {
            /* Never neither: back to the station, then try this again. */
            wifi_fallback_start(&fallback, CONFIG_ESPSIM_WIFI_JOIN_TIMEOUT, now);
            esp_wifi_stop();
            if (set_station(WIFI_MODE_STA)) {
                wifi_ok(esp_wifi_start(), "starting the station");
            }
        }
        break;
    case WIFI_DO_START_TRY:
        ESP_LOGI(TAG, "looking for \"%s\" again", sta_ssid);
        set_station(WIFI_MODE_APSTA); /* STA_START follows, and connects */
        break;
    case WIFI_DO_END_TRY:
        wifi_ok(esp_wifi_set_mode(WIFI_MODE_AP), "back to the access point alone");
        break;
    case WIFI_DO_STOP_AP:
        /* An access point beside a station is the hardest case for sharing
         * the one radio with Bluetooth. */
        ESP_LOGW(TAG, "joined the saved network: the access point is off again");
        wifi_ok(esp_wifi_set_mode(WIFI_MODE_STA), "access point off");
        ap_started = false;
        dns_stop();
        break;
    case WIFI_DO_NOTHING:
    default:
        break;
    }
}

/* Everything that changes the Wi-Fi after boot runs here, on the event
 * loop's task: no locks. */
static void on_wifi(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    int64_t now = esp_timer_get_time() / 1000000;
    wifi_action_t action = WIFI_DO_NOTHING;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        action = fallback.phase == WIFI_OWN_AP ? WIFI_DO_NOTHING : WIFI_DO_CONNECT;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        action = wifi_fallback_disconnected(&fallback, now);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        action = wifi_fallback_got_ip(&fallback);
        if (fallback.phase == WIFI_JOINED) {
            on_got_ip(data);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        action = wifi_fallback_lost_ip(&fallback, now);
    } else if (base == PANEL_EVENT) {
        action = wifi_fallback_tick(&fallback, phones_on_ap(), now);
    }
    sta_joined = fallback.phase == WIFI_JOINED;
    do_wifi(action, now);
}

static void wifi_tick(void *arg)
{
    esp_event_post(PANEL_EVENT, 0, NULL, 0, 0);
}

static void wifi_start(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    esp_netif_create_default_wifi_sta();
    esp_netif_create_default_wifi_ap();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));

    char ssid[33] = {0}, pass[65] = {0};
    if (!store_load_wifi(ssid, pass)) {
        ESP_ERROR_CHECK(start_ap() ? ESP_OK : ESP_FAIL);
        return;
    }
    memcpy(sta_cfg.sta.ssid, ssid, strlen(ssid));
    memcpy(sta_cfg.sta.password, pass, strlen(pass));
    snprintf(sta_ssid, sizeof sta_ssid, "%s", ssid);
    set_station(WIFI_MODE_STA);
    ESP_LOGI(TAG, "joining \"%s\"", sta_ssid);
    wifi_fallback_start(&fallback, CONFIG_ESPSIM_WIFI_JOIN_TIMEOUT, esp_timer_get_time() / 1000000);
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, on_wifi, NULL);
    esp_event_handler_register(PANEL_EVENT, ESP_EVENT_ANY_ID, on_wifi, NULL);
    ESP_ERROR_CHECK(esp_wifi_start());

    esp_timer_handle_t tick;
    const esp_timer_create_args_t args = {.callback = wifi_tick, .name = "wifi"};
    ESP_ERROR_CHECK(esp_timer_create(&args, &tick));
    ESP_ERROR_CHECK(esp_timer_start_periodic(tick, 1000 * 1000));
}

bool panel_sta_joined(void)
{
    return sta_joined;
}

void panel_net_status(char ssid[33], char ip[16])
{
    const char *key;
    if (sta_joined || !ap_started) {
        snprintf(ssid, 33, "%s", sta_ssid);
        key = "WIFI_STA_DEF";
    } else {
        char pass[17];
        panel_ap_credentials(ssid, pass);
        key = "WIFI_AP_DEF";
    }
    ip[0] = 0;
    esp_netif_ip_info_t info;
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey(key);
    if ((sta_joined || ap_started) && netif && esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr) {
        snprintf(ip, 16, IPSTR, IP2STR(&info.ip));
    }
}

bool panel_ap_active(void)
{
    return ap_started;
}

/* ---- HTTP -------------------------------------------------------------------- */

static esp_err_t send_status(httpd_req_t *req)
{
    if (!the_pod) {
        return httpd_resp_send_404(req); /* the board is another pump */
    }
    char json[1024];
    int n = dash_pod_status_json(the_pod, json, sizeof json);
    if (n < 0) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, n);
}

static esp_err_t get_index(httpd_req_t *req)
{
    /* The exact "/" route wins before the catch-all, so the portal's AP-mode
     * redirect has to happen here. */
    if (captive_action(req, req->uri, "GET") == PORTAL_REDIRECT_SETUP) {
        return captive_redirect_setup(req);
    }
    return pages_send_gz(req, panel_html_start, panel_html_end);
}

static int read_body(httpd_req_t *req, char *buf, size_t size)
{
    if (req->content_len >= size) {
        return -1;
    }
    size_t got = 0;
    while (got < req->content_len) {
        int r = httpd_req_recv(req, buf + got, req->content_len - got);
        if (r <= 0) {
            return -1;
        }
        got += (size_t)r;
    }
    buf[got] = 0;
    return (int)got;
}

static esp_err_t post_command(httpd_req_t *req)
{
    char body[256];
    int n = read_body(req, body, sizeof body);
    if (n < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request body");
        return ESP_OK;
    }
    const char *err = the_pod ? dash_pod_panel_command(the_pod, body, (size_t)n) : "the board is not a pod";
    if (err) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err);
        return ESP_OK;
    }
    return send_status(req);
}

/* ---- the CGM: GET /cgm (the page), /cgm/status and /cgm/command ------------- */

/* The CGM page is the same single-page panel; its script shows only the CGM
 * card when the path is /cgm. /g7 is the old URL: the page redirects, the API
 * keeps the same handlers. */
static esp_err_t get_cgm_page(httpd_req_t *req)
{
    return pages_send_gz(req, panel_html_start, panel_html_end);
}

static esp_err_t redirect_g7(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/cgm");
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_send(req, "moved to /cgm\n", HTTPD_RESP_USE_STRLEN);
}

static esp_err_t send_cgm_status(httpd_req_t *req)
{
    static char json[2600]; /* the CGM's, and the CareSens Air's; one request at a time */
    size_t n = cgm_app_status_json(json, sizeof json);
    if (n == 0) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, (ssize_t)n);
}

static esp_err_t post_cgm_command(httpd_req_t *req)
{
    char body[256];
    if (read_body(req, body, sizeof body) < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request body");
        return ESP_OK;
    }
    const char *err = cgm_app_command(body);
    if (err) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err);
        return ESP_OK;
    }
    return send_cgm_status(req);
}

/* ---- the YpsoPump: GET /ypso, POST /ypso {"command": ...} ----------------------- */

static esp_err_t send_ypso(httpd_req_t *req)
{
    char json[900];
    size_t n;
    if (boot_pump == PUMP_YPSO) {
        n = ypso_app_status_json(json, sizeof json);
        if (n == 0 || n + 20 > sizeof json) {
            return httpd_resp_send_500(req);
        }
        n--;
        n += (size_t)snprintf(json + n, sizeof json - n, ",\"active\":true}");
    } else {
        n = (size_t)snprintf(json, sizeof json, "{\"active\":false}");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, (ssize_t)n);
}

static void restart(void *arg);
void panel_restart_soon(void);

esp_err_t panel_post_ypso(httpd_req_t *req)
{
    char body[256];
    if (read_body(req, body, sizeof body) < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request body");
        return ESP_OK;
    }
    /* Switching the pump: {"command": "pumpSelect", "pump": 0 (pod) | 1 (YpsoPump)
     * | 2 (Medtrum base) | 3 (Tandem pump), "podType": 0 | 1, "fw": 0-4,
     * "fresh": true}. The board restarts. */
    if (strstr(body, "\"pumpSelect\"")) {
        long pump = -1, fw = -1, pod_type = -1, fresh = 0;
        const char *p;
        if ((p = strstr(body, "\"pump\""))) {
            pump = strtol(strchr(p, ':') + 1, NULL, 10);
        }
        if ((p = strstr(body, "\"fw\""))) {
            fw = strtol(strchr(p, ':') + 1, NULL, 10);
        }
        if ((p = strstr(body, "\"podType\""))) {
            pod_type = strtol(strchr(p, ':') + 1, NULL, 10);
        }
        fresh = strstr(body, "\"fresh\":true") != NULL;
        if (pump < PUMP_POD || pump > PUMP_TANDEM) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                "pump is 0 (Omnipod pod), 1 (YpsoPump), 2 (Medtrum base) or 3 (Tandem pump)");
            return ESP_OK;
        }
        if (pump == 1) {
            if (fw < 0 || fw >= YPSO_FW_COUNT) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "fw is 0 to 4");
                return ESP_OK;
            }
            ypso_state_t *st = malloc(sizeof *st);
            if (!st) {
                return httpd_resp_send_500(req);
            }
            /* The same pump on another firmware keeps its key and history;
             * "fresh" (or none yet) makes a new one. */
            if (fresh || !store_load_ypso(st)) {
                ypso_state_fresh(st, (ypso_fw_t)fw);
                ble_forget_bonds();
            }
            st->fw = (uint8_t)fw;
            store_save_ypso(NULL, st);
            free(st);
        } else if (pump == 2 || pump == 3) {
            /* The Medtrum base and the Tandem pump: nothing to prepare. Each
             * loads what it saved, or starts new, on the next boot. */
        } else if (pod_type == 0 || pod_type == 1) {
            pod_select_type(pod_type == 1 ? DASH_POD_O5 : DASH_POD_DASH, boot_pump == PUMP_YPSO);
        }
        if (pump != boot_pump) {
            /* Another kind of pump: the old one's bonds go, the CGM's stay. */
            static const char *const names[] = {"Omnipod pod", "YpsoPump", "Medtrum base"};
            ble_forget_half(false, boot_pump <= PUMP_MEDTRUM ? names[boot_pump] : "pump");
        }
        store_save_pump((uint8_t)pump);
        httpd_resp_sendstr(req, "{\"restarting\":true}");
        panel_restart_soon();
        return ESP_OK;
    }
    char *reply = malloc(4200);
    if (!reply) {
        return httpd_resp_send_500(req);
    }
    const char *err = boot_pump == PUMP_YPSO ? ypso_app_command(body, reply, 4200) : "the board is not a YpsoPump";
    esp_err_t r;
    if (err) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err);
        r = ESP_OK;
    } else if (reply[0]) {
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        r = httpd_resp_sendstr(req, reply);
    } else {
        r = send_ypso(req);
    }
    memset(reply, 0, 4200);
    free(reply);
    return r;
}

/* Reads a JSON string value ("key": "value") with \" and \\ escapes. */
static bool json_string(const char *j, const char *key, char *out, size_t size)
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
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) {
            p++;
        }
        if (n + 1 >= size) {
            return false;
        }
        out[n++] = *p++;
    }
    out[n] = 0;
    return *p == '"';
}

/* ---- the Medtrum base: GET /patch, POST /patch ------------------------------- */

static esp_err_t send_patch(httpd_req_t *req)
{
    if (boot_pump != PUMP_MEDTRUM) {
        return httpd_resp_send_404(req);
    }
    char json[512];
    size_t n = medtrum_app_status_json(json, sizeof json);
    if (n == 0) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, (ssize_t)n);
}

/* GET /patch/log?before=N&max=M: the patch's record log and the app's reads,
 * for the pump page's Patch history. Sent in chunks: a full answer is larger
 * than any buffer worth keeping on the handler's stack. */
typedef struct {
    httpd_req_t *req;
    char buf[1024];
    size_t len;
    bool failed;
} chunker_t;

static void chunk_flush(chunker_t *c)
{
    if (c->len > 0 && !c->failed) {
        c->failed = httpd_resp_send_chunk(c->req, c->buf, (ssize_t)c->len) != ESP_OK;
    }
    c->len = 0;
}

static void chunk_emit(void *ctx, const char *s, size_t n)
{
    chunker_t *c = ctx;
    if (c->len + n > sizeof c->buf) {
        chunk_flush(c);
    }
    if (n > sizeof c->buf) {
        if (!c->failed) {
            c->failed = httpd_resp_send_chunk(c->req, s, (ssize_t)n) != ESP_OK;
        }
        return;
    }
    memcpy(c->buf + c->len, s, n);
    c->len += n;
}

static esp_err_t send_patch_log(httpd_req_t *req)
{
    if (boot_pump != PUMP_MEDTRUM) {
        return httpd_resp_send_404(req);
    }
    char query[48], val[12];
    long before = 0, max = 0;
    if (httpd_req_get_url_query_str(req, query, sizeof query) == ESP_OK) {
        if (httpd_query_key_value(query, "before", val, sizeof val) == ESP_OK) {
            before = strtol(val, NULL, 10);
        }
        if (httpd_query_key_value(query, "max", val, sizeof val) == ESP_OK) {
            max = strtol(val, NULL, 10);
        }
    }
    if (before < 0 || before > 65535) {
        before = 0;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    chunker_t *c = calloc(1, sizeof *c);
    if (!c) {
        return httpd_resp_send_500(req);
    }
    c->req = req;
    bool ok = medtrum_app_log_json((uint16_t)before, (int)max, chunk_emit, c);
    if (!ok) {
        free(c);
        return httpd_resp_send_500(req);
    }
    chunk_flush(c);
    bool failed = c->failed;
    free(c);
    return failed ? ESP_FAIL : httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t post_patch(httpd_req_t *req)
{
    if (boot_pump != PUMP_MEDTRUM) {
        return httpd_resp_send_404(req);
    }
    char body[256];
    if (read_body(req, body, sizeof body) < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request body");
        return ESP_OK;
    }
    /* The patch core has no crash hook, so the panel reboots the base itself:
     * the phone loses its in-flight command and finds the base again. */
    char cmd[32];
    if (json_string(body, "command", cmd, sizeof cmd) && strcmp(cmd, "medtrumCrash") == 0) {
        panel_restart_soon();
        return send_patch(req);
    }
    const char *err = medtrum_app_command(body);
    if (err) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err);
        return ESP_OK;
    }
    return send_patch(req);
}

/* ---- the Tandem pump: GET /tandem, POST /tandem ------------------------------- */

static esp_err_t send_tandem(httpd_req_t *req)
{
    if (boot_pump != PUMP_TANDEM) {
        return httpd_resp_send_404(req);
    }
    char json[1024];
    size_t n = tandem_app_status_json(json, sizeof json);
    if (n == 0) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, json, (ssize_t)n);
}

static esp_err_t post_tandem(httpd_req_t *req)
{
    if (boot_pump != PUMP_TANDEM) {
        return httpd_resp_send_404(req);
    }
    char body[256];
    if (read_body(req, body, sizeof body) < 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request body");
        return ESP_OK;
    }
    const char *err = tandem_app_command(body);
    if (err) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, err);
        return ESP_OK;
    }
    return send_tandem(req);
}

static void restart(void *arg)
{
    esp_restart();
}

void panel_restart_soon(void)
{
    /* The Medtrum base writes its changes to flash a few seconds after they
     * happen; a restart must not lose them. Here, not in the timer callback:
     * this task has the stack for a flash write. */
    medtrum_app_flush();
    static esp_timer_handle_t t;
    const esp_timer_create_args_t args = {.callback = restart, .name = "restart"};
    if (!t) {
        esp_timer_create(&args, &t);
    }
    esp_timer_start_once(t, 1000 * 1000);
}

static esp_err_t save_wifi(httpd_req_t *req, bool dismiss)
{
    char body[256], ssid[33], pass[65];
    if (read_body(req, body, sizeof body) < 0 || !json_string(body, "ssid", ssid, sizeof ssid) ||
        !json_string(body, "password", pass, sizeof pass)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "want {\"ssid\": ..., \"password\": ...}");
        return ESP_OK;
    }
    if (ssid[0] && pass[0] && strlen(pass) < 8) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "a WPA2 password has at least 8 characters");
        return ESP_OK;
    }
    store_save_wifi(ssid, pass);
    if (dismiss) {
        captive_set_dismissed(req);
    }
    httpd_resp_sendstr(req, "saved; restarting\n");
    panel_restart_soon();
    return ESP_OK;
}

esp_err_t panel_post_wifi(httpd_req_t *req)
{
    return save_wifi(req, false);
}

esp_err_t panel_post_setup_wifi(httpd_req_t *req)
{
    /* /setup/wifi also dismisses the sheet, but only once the body is valid. */
    return save_wifi(req, true);
}

/* GET /tz: the board's zone. POST /tz {"tz": "<POSIX TZ>"}: the panel's
 * browser sends its own, so the board (and the pump's clock) keep local time. */
static esp_err_t get_tz(httpd_req_t *req)
{
    const char *tz = getenv("TZ");
    char out[96];
    snprintf(out, sizeof out, "{\"tz\":\"%s\"}", tz ? tz : "");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

static esp_err_t post_tz(httpd_req_t *req)
{
    char body[160] = {0}, tz[64];
    int got = 0;
    while (got < req->content_len && got < (int)sizeof body - 1) {
        int r = httpd_req_recv(req, body + got, sizeof body - 1 - got);
        if (r <= 0) {
            return httpd_resp_send_500(req);
        }
        got += r;
    }
    if (!json_string(body, "tz", tz, sizeof tz) || !tz[0]) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "want {\"tz\": \"<POSIX TZ>\"}");
        return ESP_OK;
    }
    for (const char *c = tz; *c; c++) {
        if (!((*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') ||
              strchr(",./:+-<>", *c))) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "not a POSIX TZ");
            return ESP_OK;
        }
    }
    const char *old = getenv("TZ");
    if (!old || strcmp(old, tz) != 0) {
        store_save_tz(tz);
        setenv("TZ", tz, 1);
        tzset();
        ESP_LOGI(TAG, "time zone now %s", tz); /* the pump follows within a second (ypso_app.c) */
    }
    return get_tz(req);
}

void panel_start(dash_pod_t *pod)
{
    the_pod = pod;
    boot_pump = store_load_pump();
    wifi_start();

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 12288; /* room for the larger handlers */
    /* 19 routes here, 3 remote (log, history, firmware), 2 icon, 6 settings,
     * 3 pump and 4 captive (the last is the wildcard catch-all): 37, with
     * headroom. The table is allocated once at start, a pointer per slot, so
     * spare slots cost 4 bytes each. */
    cfg.max_uri_handlers = 64;
    cfg.uri_match_fn = httpd_uri_match_wildcard; /* for the portal's catch-all */
    httpd_handle_t server = NULL;
    ESP_ERROR_CHECK(httpd_start(&server, &cfg));
    const httpd_uri_t routes[] = {
        {.uri = "/", .method = HTTP_GET, .handler = get_index},
        {.uri = "/status", .method = HTTP_GET, .handler = send_status},
        {.uri = "/command", .method = HTTP_POST, .handler = post_command},
        {.uri = "/wifi", .method = HTTP_POST, .handler = panel_post_wifi},
        {.uri = "/cgm", .method = HTTP_GET, .handler = get_cgm_page},
        {.uri = "/g7", .method = HTTP_GET, .handler = redirect_g7},
        {.uri = "/cgm/status", .method = HTTP_GET, .handler = send_cgm_status},
        {.uri = "/g7/status", .method = HTTP_GET, .handler = send_cgm_status},
        {.uri = "/cgm/command", .method = HTTP_POST, .handler = post_cgm_command},
        {.uri = "/g7/command", .method = HTTP_POST, .handler = post_cgm_command},
        {.uri = "/ypso", .method = HTTP_GET, .handler = send_ypso},
        {.uri = "/ypso", .method = HTTP_POST, .handler = panel_post_ypso},
        {.uri = "/patch", .method = HTTP_GET, .handler = send_patch},
        {.uri = "/patch", .method = HTTP_POST, .handler = post_patch},
        {.uri = "/patch/log", .method = HTTP_GET, .handler = send_patch_log},
        {.uri = "/tandem", .method = HTTP_GET, .handler = send_tandem},
        {.uri = "/tandem", .method = HTTP_POST, .handler = post_tandem},
        {.uri = "/tz", .method = HTTP_GET, .handler = get_tz},
        {.uri = "/tz", .method = HTTP_POST, .handler = post_tz},
    };
    for (size_t i = 0; i < sizeof routes / sizeof routes[0]; i++) {
        httpd_register_uri_handler(server, &routes[i]);
    }
    remote_start(server); /* before the pages: the portal's catch-all goes last */
    esp_err_t err = pages_register(server);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "registering the pages: %s", esp_err_to_name(err));
    }
}
