/* The ESP32 side of ESP-Sim: radio, storage and control panel.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "air.h"
#include "cgm.h"
#include "dash.h"
#include "medtrum.h"
#include "screen.h"
#include "tandem.h"
#include "ypso.h"

/* Which device the board is, as store_load_pump() persists it. One at a time;
 * the panel switches and restarts. */
#define PUMP_POD 0
#define PUMP_YPSO 1
#define PUMP_MEDTRUM 2
#define PUMP_TANDEM 3

/* ble.c: the pump's (pod, YpsoPump or Medtrum base) and the CGM's GATT
 * services and advertising (NimBLE). The pump's services are fixed at boot. */
void ble_start(uint8_t pump, uint8_t ypso_fw, const char *name); /* name: the YpsoPump's or the Tandem pump's */
int32_t ble_passkey(void);    /* the pairing passkey waiting to be typed on the phone, -1 if none */
void ble_forget_bonds(void);
/* A device swap: forget every bond of the CGM's half (cgm) or the pump's,
 * keep the other's; logs "bonds forgotten for the old <device>: N". */
size_t ble_forget_half(bool cgm, const char *old_device);
/* The dash_io_t radio half: events from the phone, notifications to it. */
bool ble_next_event(void *ctx, dash_ev_t *ev, uint32_t timeout_ms);
void ble_notify_cmd(void *ctx, const uint8_t *p, size_t n);
void ble_notify_data(void *ctx, const uint8_t *p, size_t n);
void ble_disconnect(void *ctx);
void ble_advertise(void *ctx, const dash_adv_t *adv);
bool ble_connected(void);
/* The cgm_io_t radio half, for the CGM's own advertising set and connection. */
void ble_cgm_send(void *ctx, cgm_chr_t chr, const uint8_t *p, size_t n);
void ble_cgm_disconnect(void *ctx);
void ble_cgm_advertise(void *ctx, bool on, const char *name, const uint8_t addr[6]);
/* The air_io_t radio half: the CareSens Air on the CGM's advertising set, links in slots 0-1. */
void ble_air_send(void *ctx, int slot, air_chr_t chr, const uint8_t *p, size_t n);
void ble_air_disconnect(void *ctx, int slot);
void ble_air_advertise(void *ctx, bool on, const char *name, const uint8_t addr[6]);
void ble_air_forget(void *ctx, const air_peer_t *peer);
bool ble_air_adv_active(void *ctx); /* the CGM's advertising set is on air */
void ble_diag_line(void);           /* logs the radio's links and advertising sets */
void ble_adv_watch(int64_t now);    /* once a second: start again a set left off (adv_watch.c) */

/* ble.c: the Medtrum patch's radio half, the medtrum_io_t side. */
bool ble_medtrum_next_event(void *ctx, medtrum_ev_t *ev, uint32_t timeout_ms);
void ble_medtrum_notify(void *ctx, const uint8_t *p, size_t n);        /* WRITE: responses */
void ble_medtrum_notify_status(void *ctx, const uint8_t *p, size_t n); /* READ: notifications */
void ble_medtrum_disconnect(void *ctx);
void ble_medtrum_advertise(void *ctx, bool on, const uint8_t sn[4]);
bool ble_medtrum_connected(void);

/* ble.c: the Tandem pump's radio half. What the phone does comes as events,
 * for the pump's own task to handle. */
#define TANDEM_EV_CONNECTED 0    /* number: the ATT MTU */
#define TANDEM_EV_DISCONNECTED 1
#define TANDEM_EV_MTU 2          /* number: the ATT MTU */
#define TANDEM_EV_SUBSCRIBE 3    /* chr; number: 1 on, 0 off */
#define TANDEM_EV_WRITE 4        /* chr, data */
#define TANDEM_WRITE_MAX 248     /* an ATT write at the largest MTU the board takes */
typedef struct {
    uint8_t type;
    uint8_t chr; /* td_chr_t */
    uint16_t number;
    uint16_t len;
    uint8_t data[TANDEM_WRITE_MAX];
} tandem_ev_t;
bool ble_tandem_next_event(tandem_ev_t *ev, uint32_t timeout_ticks);
void ble_tandem_notify(td_chr_t chr, const uint8_t *p, size_t n);
void ble_tandem_disconnect(void);
void ble_tandem_advertise(td_pairing_state_t state, const char *name);

/* tandem_app.c: the simulated Tandem pump. */
void tandem_app_start(void);
void tandem_app_advertise(void);
const tandem_state_t *tandem_app_state(void);
size_t tandem_app_status_json(char *out, size_t cap);
void tandem_app_display_status(sim_status_t *s); /* the status screen's lines */
const char *tandem_app_command(const char *body); /* NULL, or what was wrong */

/* cgm_app.c: the simulated Dexcom G6 or G7. */
void cgm_app_start(void);
void cgm_app_on_connect(void);
void cgm_app_on_disconnect(void);
void cgm_app_on_subscribe(cgm_chr_t chr, bool on);
void cgm_app_on_write(cgm_chr_t chr, const uint8_t *p, size_t n);
size_t cgm_app_on_read(cgm_chr_t chr, uint8_t *out, size_t cap);
size_t cgm_app_status_json(char *out, size_t cap);
const char *cgm_app_command(const char *body); /* NULL, or what was wrong */
/* cgm_app.c: the simulated CareSens Air, when it is the board's CGM. */
bool cgm_app_is_air(void);
bool air_app_on_connect(int slot, const air_peer_t *peer);
void air_app_on_disconnect(int slot);
void air_app_on_mtu(int slot, uint16_t mtu);
void air_app_on_subscribe(int slot, air_chr_t chr, bool on);
void air_app_on_identity(int slot, const air_peer_t *id);
bool air_app_pair_allowed(int slot);
bool air_app_may_pair(int slot, uint32_t *pin);
/* true: the Air keeps this link's bond (its rules accepted it). */
bool air_app_on_encrypted(int slot, const air_peer_t *id, bool authenticated);
int air_app_on_write(int slot, air_chr_t chr, const uint8_t *p, size_t n);
size_t air_app_on_read(int slot, air_chr_t chr, uint8_t *out, size_t cap);

/* main.c: the pod's state, read-only (the CGM's virtual person reads its
 * deliveries); NULL when the board is another pump. */
const dash_state_t *pod_state(void);
/* The panel's pump switch to a pod: a new one of this type when the type
 * changes, or always with always_new; saved for the next boot. */
void pod_select_type(dash_pod_type_t type, bool always_new);

/* display.c: the board's own screen, if it has one (CONFIG_ESPSIM_DISPLAY):
 * the network, then each running simulator in turn. */
void display_start(uint8_t pump);
/* What each simulator shows there. */
void pod_display_status(sim_status_t *s);
void ypso_app_display_status(sim_status_t *s);
void medtrum_app_display_status(sim_status_t *s);
bool cgm_app_display_status(sim_status_t *s); /* false: no sensor (CGM off); also the CareSens Air */

/* medtrum_app.c: the simulated Medtrum Nano patch. */
#define MEDTRUM_STATE_MAGIC 0x4d445452u /* "MDTR" */
/* 2: the delivery model gained the record log's open segment. A version-1
 * save keeps its base identity (serial, model) and starts a fresh patch. */
#define MEDTRUM_STATE_VERSION 2u

/* What survives a reboot: the base identity and the delivery model. The
 * session (auth, token) does not. */
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint8_t sn[4]; /* the advertised serial, as the app reads it */
    uint8_t device_type;
    uint8_t sw_version[3];
    medtrum_status_t status;
    medtrum_delivery_t delivery;
} medtrum_saved_t;

/* The newest records of the patch's log, saved under their own key: the
 * whole log (MEDTRUM_LOG_CAP) does not fit in NVS. After a reboot, an older
 * record answers "no record", as if the ring had wrapped. */
#define MEDTRUM_LOG_MAGIC 0x4d444c47u /* "MDLG" */
#define MEDTRUM_LOG_SAVE 128
typedef struct {
    uint32_t magic;
    uint16_t patch_id;
    uint16_t first_seq; /* the sequence of recs[0] */
    uint16_t count;
    uint16_t pad;
    medtrum_rec_t recs[MEDTRUM_LOG_SAVE]; /* oldest first */
} medtrum_saved_log_t;

void medtrum_app_start(void);
bool medtrum_app_state_valid(const medtrum_saved_t *st);
/* Writes any change not yet in flash now: before a restart. */
void medtrum_app_flush(void);
/* The control panel: GET /patch's JSON, and POST /patch's command. */
size_t medtrum_app_status_json(char *out, size_t cap);
/* GET /patch/log: the log's records (newest first, `max` of them, all older
 * than `before` when it is not 0) and the app's recent reads, as JSON. Calls
 * emit for each piece, outside the patch lock. Returns false if the base is
 * not running. */
bool medtrum_app_log_json(uint16_t before, int max, void (*emit)(void *ctx, const char *s, size_t n),
                          void *ctx);
const char *medtrum_app_command(const char *body);

/* ypso_app.c: the simulated YpsoPump. */
void ypso_app_start(void);
const ypso_state_t *ypso_app_state(void);
void ypso_app_on_connect(void);
void ypso_app_on_disconnect(void);
int ypso_app_on_read(ypso_chr_t c, uint8_t *out, size_t cap, size_t *len);
int ypso_app_on_write(ypso_chr_t c, const uint8_t *p, size_t n);
size_t ypso_app_status_json(char *out, size_t cap);
size_t ypso_app_history_text(char *out, size_t cap, int max); /* newest first, as text */
uint32_t ypso_app_delivered(void); /* hundredths of a unit, ever */
/* POST /ypso. Returns NULL, or what was wrong; *reply, when set, is the JSON answer. */
const char *ypso_app_command(const char *body, char *reply, size_t cap);

/* store.c: NVS. */
void store_init(void);
bool store_load_state(dash_state_t *st);
void store_save_state(void *ctx, const dash_state_t *st);
bool store_load_wifi(char ssid[33], char password[65]);
void store_save_wifi(const char *ssid, const char *password);
bool store_load_cgm(cgm_state_t *st);
bool store_load_tandem(tandem_state_t *st);
void store_save_tandem(void *ctx, const tandem_state_t *st);
/* Which pump the board is: 0 an Omnipod pod, 1 a YpsoPump, 2 a Medtrum base, 3 a Tandem pump. */
uint8_t store_load_pump(void);
void store_save_pump(uint8_t pump);
/* Reads what is saved, however long; returns the bytes it held (0: nothing),
 * so a save from an older layout can still give up its base identity. */
size_t store_load_medtrum(medtrum_saved_t *st);
void store_save_medtrum(void *ctx, const medtrum_saved_t *st);
bool store_load_medtrum_log(medtrum_saved_log_t *l);
void store_save_medtrum_log(const medtrum_saved_log_t *l);
bool store_load_ypso(ypso_state_t *st);
bool store_load_ypso_open(void);
size_t store_load_ypso_peers(uint8_t *out, size_t cap);
void store_save_ypso_peers(const uint8_t *p, size_t n);
void store_save_ypso_open(bool open);
void store_save_ypso(void *ctx, const ypso_state_t *st);
void store_save_cgm(void *ctx, const cgm_state_t *st);
bool store_load_air(air_state_t *st);
void store_save_air(void *ctx, const air_state_t *st);
/* The CareSens Air's vendor app key (AIR_KEY_LEN bytes), from the panel; never in the repository. */
bool store_load_air_key(uint8_t key[AIR_KEY_LEN]);
void store_save_air_key(const uint8_t *key); /* NULL: erase */

/* panel.c: Wi-Fi (station or access point) and the HTTP control panel. */
void panel_start(dash_pod_t *pod);
/* Whether the station is on a joined network (it has an address). */
bool panel_sta_joined(void);
/* Whether the board is running its own access point, and its credentials. */
bool panel_ap_active(void);
void panel_ap_credentials(char ssid[33], char pass[17]);
/* The network the panel is on, for the screen: the joined network and its
 * address, else the board's own access point and its address. ip is "" while
 * joining. */
void panel_net_status(char ssid[33], char ip[16]);
/* The panel's restart-after-a-second path, shared by the page handlers. */
void panel_restart_soon(void);

/* dns.c: the captive portal's DNS responder, started and stopped with the AP. */
void dns_start(void);
void dns_stop(void);

/* remote.c: the log at GET /log and new firmware at POST /ota, over Wi-Fi. */
void remote_log_init(void); /* first thing at boot: keeps the log's last CONFIG_ESPSIM_LOG_KB KB */
void remote_start(void *httpd_server);
void ypso_app_clock_changed(void); /* the board's time or zone changed: the pump follows */
bool store_load_clock(int64_t *t);
void store_save_clock(int64_t t);
bool store_load_tz(char tz[64]);
void store_save_tz(const char *tz);
