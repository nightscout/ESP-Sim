/*
 * Bluetooth on NimBLE. One board, two devices: the pump (an Omnipod pod, or
 * a YpsoPump), from the chip's public address, and (when one is switched on)
 * a CGM (a Dexcom G6 or G7, or a CareSens Air), from a random static address of its own. Each is a
 * separate advertising set, so the phone sees two peripherals and can be connected to both at once.
 * The Air can take a second central (a panel setting): its links are CGM slots 0 and 1.
 *
 * They share one GATT database (NimBLE has one per host), so each device's
 * services are visible on the other's connection too: the apps pick their
 * device by advertisement and name, and writes to the other device's
 * characteristics are ignored. The GAP device name is answered per
 * connection, because the apps read it after connecting.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gatt/ble_svc_gatt.h"

#include "adv_watch.h"
#include "bond_half.h"
#include "dash_internal.h"
#include "ypso.h"

void ble_store_config_init(void);
int ble_store_config_read(int obj_type, const union ble_store_key *key, union ble_store_value *val);
int ble_store_config_write(int obj_type, const union ble_store_value *val);
int ble_store_config_delete(int obj_type, const union ble_store_key *key);
/* NimBLE's (ble_hs_pvcy_priv.h): a peer's IRK into the controller's resolving list. */
int ble_hs_pvcy_add_entry(const uint8_t *addr, uint8_t addrtype, const uint8_t *irk);

static const char *TAG = "ble";

#define POD_INSTANCE 0
#define CGM_INSTANCE 1

/* 1a7e4024-e3ed-4464-8b7e-751e03d0dc5f and its two characteristics, as
 * NimBLE wants 128-bit UUIDs: least significant byte first. */
#define DASH_UUID(b12, b13) \
    BLE_UUID128_INIT(0x5f, 0xdc, 0xd0, 0x03, 0x1e, 0x75, 0x7e, 0x8b, 0x64, 0x44, 0xed, 0xe3, b12, b13, 0x7e, 0x1a)

static const ble_uuid128_t svc_uuid = DASH_UUID(0x24, 0x40);
static const ble_uuid128_t cmd_uuid = DASH_UUID(0x41, 0x24);
static const ble_uuid128_t data_uuid = DASH_UUID(0x42, 0x24);    /* DASH */
static const ble_uuid128_t o5_data_uuid = DASH_UUID(0x43, 0x24); /* Omnipod 5 */

/* Medtrum: 669A9001-0008-968F-E311-6050405558B3 with READ 669a9120-... and
 * WRITE 669a9101-... . Both notify: responses go on WRITE, the status
 * notifications on READ. */
#define MEDTRUM_UUID(b12, b13) \
    BLE_UUID128_INIT(0xb3, 0x58, 0x55, 0x40, 0x50, 0x60, 0x11, 0xe3, 0x8f, 0x96, 0x08, 0x00, b12, b13, \
                     0x9a, 0x66)

static const ble_uuid128_t medtrum_svc_uuid = MEDTRUM_UUID(0x01, 0x90);
static const ble_uuid128_t medtrum_read_uuid = MEDTRUM_UUID(0x20, 0x91);
static const ble_uuid128_t medtrum_write_uuid = MEDTRUM_UUID(0x01, 0x91);

/* Dexcom: F808xxxx-849E-531C-C594-30F1F86A4EA5. */
#define DEX_UUID(b12, b13) \
    BLE_UUID128_INIT(0xa5, 0x4e, 0x6a, 0xf8, 0xf1, 0x30, 0x94, 0xc5, 0x1c, 0x53, 0x9e, 0x84, b12, b13, 0x08, 0xf8)

static const ble_uuid128_t dex_svc_uuid = DEX_UUID(0x32, 0x35);
static const ble_uuid128_t dex_chr_uuid[CGM_CHR_COUNT] = {
    [CGM_CHR_COMM] = DEX_UUID(0x33, 0x35),
    [CGM_CHR_CONTROL] = DEX_UUID(0x34, 0x35),
    [CGM_CHR_AUTH] = DEX_UUID(0x35, 0x35),
    [CGM_CHR_BACKFILL] = DEX_UUID(0x36, 0x35),
};
static const ble_uuid16_t dex_adv_uuid = BLE_UUID16_INIT(0xfebc);

/* CareSens Air: c4deXXXX-5a9d-11e9-8647-d663bd873d93 (Juggluco's
 * AirGattCallback.java). Which service holds which characteristic is
 * inferred: Juggluco finds them by UUID across all three. */
#define AIR_UUID(x)                                                                                            \
    BLE_UUID128_INIT(0x93, 0x3d, 0x87, 0xbd, 0x63, 0xd6, 0x47, 0x86, 0xe9, 0x11, 0x9d, 0x5a, (x) & 0xff, (x) >> 8, \
                     0xde, 0xc4)

static const ble_uuid128_t air_svc_info = AIR_UUID(0x7bda);
static const ble_uuid128_t air_svc_scan = AIR_UUID(0x9a20); /* advertised */
static const ble_uuid128_t air_svc_ctl = AIR_UUID(0x9dc2);
static const ble_uuid128_t air_chr_uuid[AIR_CHR_COUNT] = {
    [AIR_CHR_INFO1] = AIR_UUID(0x7e96),     [AIR_CHR_MODEL] = AIR_UUID(0x83c8),
    [AIR_CHR_SERIAL] = AIR_UUID(0x8544),    [AIR_CHR_FW] = AIR_UUID(0x86a2),
    [AIR_CHR_HW] = AIR_UUID(0x87e2),        [AIR_CHR_SW] = AIR_UUID(0x89ae),
    [AIR_CHR_MANUFACTURER] = AIR_UUID(0x8af8), [AIR_CHR_RECORDS] = AIR_UUID(0x9b74),
    [AIR_CHR_CONTROL] = AIR_UUID(0x9ee4),   [AIR_CHR_HANDSHAKE] = AIR_UUID(0xc61c),
};

static const ble_uuid16_t gap_svc_uuid = BLE_UUID16_INIT(0x1800);
static const ble_uuid16_t gap_name_uuid = BLE_UUID16_INIT(0x2a00);
static const ble_uuid16_t gap_appearance_uuid = BLE_UUID16_INIT(0x2a01);

static QueueHandle_t events;
static QueueHandle_t medtrum_events;
static QueueHandle_t tandem_events;
static bool ypso_mode;
static bool medtrum_mode;
static bool tandem_mode;
static uint8_t ypso_fw_id;
static char ypso_adv_name[24];
static int32_t passkey_shown = -1; /* -1: none waiting */
static uint16_t cmd_handle, data_handle, o5_data_handle;
static uint16_t dex_handle[CGM_CHR_COUNT];
static uint16_t air_handle[AIR_CHR_COUNT];
static uint16_t medtrum_read_handle, medtrum_write_handle;
static volatile uint16_t pod_conn = BLE_HS_CONN_HANDLE_NONE;
/* The CGM's links: a Dexcom uses slot 0 only, an Air one or two. */
static volatile uint16_t cgm_conns[AIR_CONNS] = {BLE_HS_CONN_HANDLE_NONE, BLE_HS_CONN_HANDLE_NONE};
#define cgm_conn (cgm_conns[0])
static volatile uint16_t medtrum_conn = BLE_HS_CONN_HANDLE_NONE;
static volatile bool medtrum_status_notify;
static uint16_t tandem_handle[TD_CHR_COUNT];
static volatile uint16_t tandem_conn = BLE_HS_CONN_HANDLE_NONE;
static uint8_t own_addr_type;
static volatile bool synced;

static SemaphoreHandle_t adv_mu; /* the advertisements' contents below */
static dash_pod_type_t adv_type;
static bool adv_has_id, adv_has_pdm_id;
static uint8_t adv_id[4], adv_pdm_id[4], adv_fault, adv_alerts;
static bool cgm_adv_on;
static bool cgm_adv_air; /* advertise as a CareSens Air, not a Dexcom */
static char cgm_adv_name[16];
static uint8_t cgm_adv_addr[6];
static bool medtrum_adv_on;
static uint8_t medtrum_adv_sn[4];
static bool tandem_adv_set; /* the pump has said what to advertise */
static td_pairing_state_t tandem_adv_state;
static char tandem_adv_name[24];

static void push(uint8_t type, const uint8_t *data, size_t n)
{
    dash_ev_t ev = {.type = type, .len = (uint8_t)n};
    if (n) {
        memcpy(ev.data, data, n);
    }
    if (xQueueSend(events, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "event queue full: a packet from the phone was dropped");
    }
}

static void push_medtrum(uint8_t type, const uint8_t *data, size_t n)
{
    medtrum_ev_t ev = {.type = type, .len = (uint8_t)n};
    if (n) {
        memcpy(ev.data, data, n);
    }
    if (xQueueSend(medtrum_events, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Medtrum event queue full: a packet from the phone was dropped");
    }
}

static int flat(struct os_mbuf *om, uint8_t *buf, size_t cap, uint16_t *len)
{
    if (OS_MBUF_PKTLEN(om) > cap) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    return ble_hs_mbuf_to_flat(om, buf, (uint16_t)cap, len) == 0 ? 0 : BLE_ATT_ERR_UNLIKELY;
}

/* ---- the pod's characteristics ------------------------------------------- */

static int pod_access(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_REQ_NOT_SUPPORTED;
    }
    uint8_t buf[DASH_PKT_MAX];
    uint16_t len = 0;
    int rc = flat(ctxt->om, buf, sizeof buf, &len);
    if (rc != 0 || conn_handle != pod_conn) {
        return rc; /* another device's connection: ignored */
    }
    push(attr_handle == cmd_handle ? DASH_EV_CMD : DASH_EV_DATA, buf, len);
    return 0;
}

/* ---- the Medtrum patch's characteristics --------------------------------- */

static int medtrum_read_access(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt,
                               void *arg)
{
    /* The READ characteristic only carries notifications; a read is empty. */
    return ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR ? 0 : BLE_ATT_ERR_REQ_NOT_SUPPORTED;
}

static int medtrum_write_access(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt,
                                void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_REQ_NOT_SUPPORTED;
    }
    uint8_t buf[MEDTRUM_FRAME_MAX];
    uint16_t len = 0;
    int rc = flat(ctxt->om, buf, sizeof buf, &len);
    if (rc != 0 || conn_handle != medtrum_conn) {
        return rc; /* another device's connection: ignored */
    }
    push_medtrum(MEDTRUM_EV_WRITE, buf, len);
    return 0;
}

/* ---- the CGM's characteristics ------------------------------------------- */

static int dex_access(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    cgm_chr_t chr = (cgm_chr_t)(intptr_t)arg;
    bool ours = conn_handle == cgm_conn;
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        uint8_t buf[32];
        size_t n = ours ? cgm_app_on_read(chr, buf, sizeof buf) : 0;
        return os_mbuf_append(ctxt->om, buf, n) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_REQ_NOT_SUPPORTED;
    }
    uint8_t buf[32];
    uint16_t len = 0;
    int rc = flat(ctxt->om, buf, sizeof buf, &len);
    if (rc == 0 && ours) {
        cgm_app_on_write(chr, buf, len);
    }
    return rc;
}

static int cgm_slot(uint16_t h)
{
    for (int i = 0; i < AIR_CONNS; i++) {
        if (h != BLE_HS_CONN_HANDLE_NONE && cgm_conns[i] == h) {
            return i;
        }
    }
    return -1;
}

/* ---- the CareSens Air's characteristics -------------------------------------- */

static int air_access(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    air_chr_t chr = (air_chr_t)(intptr_t)arg;
    int slot = cgm_app_is_air() ? cgm_slot(conn_handle) : -1;
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        uint8_t buf[32];
        size_t n = slot >= 0 ? air_app_on_read(slot, chr, buf, sizeof buf) : 0;
        return os_mbuf_append(ctxt->om, buf, n) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_REQ_NOT_SUPPORTED;
    }
    uint8_t buf[64];
    uint16_t len = 0;
    int rc = flat(ctxt->om, buf, sizeof buf, &len);
    if (rc != 0 || slot < 0) {
        return rc; /* another device's connection: ignored */
    }
    return air_app_on_write(slot, chr, buf, len) == AIR_WRITE_AUTH ? BLE_ATT_ERR_INSUFFICIENT_AUTHEN : 0;
}

/* ---- GAP: the name depends on which device the phone connected to ---------- */

static int gap_access(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_REQ_NOT_SUPPORTED;
    }
    if (ble_uuid_cmp(ctxt->chr->uuid, &gap_appearance_uuid.u) == 0) {
        uint16_t appearance = 0;
        return os_mbuf_append(ctxt->om, &appearance, 2) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    char name[24];
    xSemaphoreTake(adv_mu, portMAX_DELAY);
    if (cgm_slot(conn_handle) >= 0) {
        strcpy(name, cgm_adv_name);
    } else if (ypso_mode) {
        strcpy(name, ypso_adv_name);
    } else if (tandem_mode) {
        strcpy(name, tandem_adv_name);
    } else if (medtrum_mode) {
        strcpy(name, "MT");
    } else {
        strcpy(name, DASH_ADVERTISED_NAME);
    }
    xSemaphoreGive(adv_mu);
    return os_mbuf_append(ctxt->om, name, strlen(name)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}


/* ---- the YpsoPump's services, built at boot for the chosen firmware ---------- */

static uint16_t ypso_handle[YC_COUNT];
/* The table NimBLE keeps pointers into for as long as it runs: made only on
 * a board that is a YpsoPump. */
static struct ypso_gatt {
    ble_uuid128_t svc_uuid[YS_COUNT], chr_uuid[YC_COUNT];
    struct ble_gatt_chr_def chrs[YS_COUNT][24];
    struct ble_gatt_svc_def svcs[YS_COUNT + 1];
} *yg;

static int ypso_access(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    ypso_chr_t c = (ypso_chr_t)(intptr_t)arg;
    if (conn_handle != pod_conn) {
        return BLE_ATT_ERR_UNLIKELY; /* the CGM's connection */
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        uint8_t buf[64];
        size_t n = 0;
        int rc = ypso_app_on_read(c, buf, sizeof buf, &n);
        ESP_LOGI(TAG, "ypso read  chr %d (%s): %s %u bytes", (int)c, ypso_chr(c)->uuid + 24, rc ? "refused" : "ok",
                 rc ? (unsigned)rc : (unsigned)n);
        if (rc != 0) {
            return rc;
        }
        return os_mbuf_append(ctxt->om, buf, n) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_REQ_NOT_SUPPORTED;
    }
    uint8_t buf[YPSO_PKT + 8];
    uint16_t len = 0;
    int rc = flat(ctxt->om, buf, sizeof buf, &len);
    if (rc == 0) {
        rc = ypso_app_on_write(c, buf, len);
    }
    ESP_LOGI(TAG, "ypso write chr %d (%s): %u bytes, %s 0x%02x", (int)c, ypso_chr(c)->uuid + 24, (unsigned)len,
             rc ? "refused" : "ok", (unsigned)rc);
    return rc;
}

static void ypso_build(void)
{
    yg = calloc(1, sizeof *yg);
    if (!yg) {
        ESP_LOGE(TAG, "no memory for the YpsoPump's services");
        abort();
    }
    int k = 0;
    for (int s = 0; s < YS_COUNT; s++) {
        if (!ypso_has_svc((ypso_fw_t)ypso_fw_id, (ypso_svc_t)s)) {
            continue;
        }
        yg->svc_uuid[s].u.type = BLE_UUID_TYPE_128;
        ypso_uuid_le(ypso_svc_uuid((ypso_svc_t)s), yg->svc_uuid[s].value);
        int j = 0;
        for (int c = 0; c < YC_COUNT; c++) {
            const ypso_chr_info_t *ci = ypso_chr((ypso_chr_t)c);
            if (ci->svc != s || !ypso_has_chr((ypso_fw_t)ypso_fw_id, (ypso_chr_t)c)) {
                continue;
            }
            yg->chr_uuid[c].u.type = BLE_UUID_TYPE_128;
            ypso_uuid_le(ci->uuid, yg->chr_uuid[c].value);
            /* Like the pump: nothing but its version strings until the phone has
             * bonded (an unencrypted link gets ATT 0x05 and pairs). */
            bool open = ci->clear && c != YC_AUTH_PASSWORD && c != YC_EXTENDED_READ && c != YC_WRITE_CHALLENGE;
            ble_gatt_chr_flags fl = 0;
            if (ci->read) {
                fl |= BLE_GATT_CHR_F_READ | (open ? 0 : BLE_GATT_CHR_F_READ_ENC);
            }
            if (ci->write) {
                fl |= BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC;
            }
            yg->chrs[s][j++] = (struct ble_gatt_chr_def){
                .uuid = &yg->chr_uuid[c].u,
                .access_cb = ypso_access,
                .arg = (void *)(intptr_t)c,
                .flags = fl,
                .val_handle = &ypso_handle[c],
            };
        }
        yg->chrs[s][j] = (struct ble_gatt_chr_def){0};
        yg->svcs[k++] = (struct ble_gatt_svc_def){
            .type = BLE_GATT_SVC_TYPE_PRIMARY,
            .uuid = &yg->svc_uuid[s].u,
            .characteristics = yg->chrs[s],
        };
    }
    yg->svcs[k] = (struct ble_gatt_svc_def){0};
}

#define DEX_CHR(c, fl) \
    {.uuid = &dex_chr_uuid[c].u, .access_cb = dex_access, .arg = (void *)(intptr_t)(c), .flags = (fl), \
     .val_handle = &dex_handle[c]}

static const struct ble_gatt_svc_def gap_services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &gap_svc_uuid.u,
        .characteristics =
            (struct ble_gatt_chr_def[]){
                {.uuid = &gap_name_uuid.u, .access_cb = gap_access, .flags = BLE_GATT_CHR_F_READ},
                {.uuid = &gap_appearance_uuid.u, .access_cb = gap_access, .flags = BLE_GATT_CHR_F_READ},
                {0},
            },
    },
    {0},
};

static const struct ble_gatt_svc_def pod_services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &svc_uuid.u,
        .characteristics =
            (struct ble_gatt_chr_def[]){
                {
                    .uuid = &cmd_uuid.u,
                    .access_cb = pod_access,
                    .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_NOTIFY,
                    .val_handle = &cmd_handle,
                },
                {
                    .uuid = &data_uuid.u,
                    .access_cb = pod_access,
                    .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_NOTIFY,
                    .val_handle = &data_handle,
                },
                {
                    .uuid = &o5_data_uuid.u,
                    .access_cb = pod_access,
                    .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_NOTIFY,
                    .val_handle = &o5_data_handle,
                },
                {0},
            },
    },
    {0},
};

static const struct ble_gatt_svc_def medtrum_services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &medtrum_svc_uuid.u,
        .characteristics =
            (struct ble_gatt_chr_def[]){
                {
                    .uuid = &medtrum_read_uuid.u,
                    .access_cb = medtrum_read_access,
                    .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
                    .val_handle = &medtrum_read_handle,
                },
                {
                    .uuid = &medtrum_write_uuid.u,
                    .access_cb = medtrum_write_access,
                    .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_NOTIFY,
                    .val_handle = &medtrum_write_handle,
                },
                {0},
            },
    },
    {0},
};

/* ---- the Tandem pump's services ---------------------------------------------------
 *
 * As a Mobi's, from faketandem's capture of one: Device Information, the
 * pump's service 0xFDFB with its six characteristics, and 0xFDFA, whose two
 * characteristics the apps find but do not use. */

static void push_tandem(uint8_t type, uint8_t chr, uint16_t number, const uint8_t *data, size_t n)
{
    static tandem_ev_t ev; /* only the Bluetooth host's task sends */
    ev.type = type;
    ev.chr = chr;
    ev.number = number;
    ev.len = (uint16_t)n;
    if (n) {
        memcpy(ev.data, data, n);
    }
    if (xQueueSend(tandem_events, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Tandem event queue full: a packet from the phone was dropped");
    }
}

static int tandem_access(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    td_chr_t chr = (td_chr_t)(intptr_t)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR || !td_chr_writable(chr)) {
        return BLE_ATT_ERR_REQ_NOT_SUPPORTED;
    }
    uint8_t buf[TANDEM_WRITE_MAX];
    uint16_t len = 0;
    int rc = flat(ctxt->om, buf, sizeof buf, &len);
    if (rc != 0 || conn_handle != tandem_conn) {
        return rc;
    }
    push_tandem(TANDEM_EV_WRITE, (uint8_t)chr, 0, buf, len);
    return 0;
}

/* Device Information, as a Mobi answers: its model is "X2" all the same, and
 * its serial number string is the end of its name. */
static int tandem_dis_access(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_REQ_NOT_SUPPORTED;
    }
    char serial[24];
    const char *text = arg;
    if (!text) {
        xSemaphoreTake(adv_mu, portMAX_DELAY);
        size_t n = strlen(tandem_adv_name);
        strcpy(serial, n > 9 ? tandem_adv_name + 9 : tandem_adv_name);
        xSemaphoreGive(adv_mu);
        text = serial;
    }
    return os_mbuf_append(ctxt->om, text, strlen(text)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int tandem_unused_access(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt,
                                void *arg)
{
    return ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR ? 0 : BLE_ATT_ERR_REQ_NOT_SUPPORTED;
}

static const ble_uuid16_t tandem_svc_uuid = BLE_UUID16_INIT(TD_SERVICE_UUID16);
static const ble_uuid16_t tandem_fdfa_uuid = BLE_UUID16_INIT(0xfdfa);
static const ble_uuid16_t dis_svc_uuid = BLE_UUID16_INIT(0x180a);
static const ble_uuid16_t dis_manufacturer_uuid = BLE_UUID16_INIT(0x2a29);
static const ble_uuid16_t dis_model_uuid = BLE_UUID16_INIT(0x2a24);
static const ble_uuid16_t dis_serial_uuid = BLE_UUID16_INIT(0x2a25);
static const ble_uuid16_t dis_software_uuid = BLE_UUID16_INIT(0x2a28);
static ble_uuid128_t tandem_chr_uuid[TD_CHR_COUNT], tandem_ffe7_uuid, tandem_ffe8_uuid;
static uint16_t tandem_ffe8_handle;
static struct ble_gatt_chr_def tandem_chrs[TD_CHR_COUNT + 1];
static struct ble_gatt_svc_def tandem_svcs[4];

static void tandem_build(void)
{
    /* In the order a pump lists them: by UUID. */
    static const td_chr_t order[TD_CHR_COUNT] = {TD_CHR_CURRENT_STATUS, TD_CHR_QUALIFYING_EVENTS, TD_CHR_HISTORY_LOG,
                                                 TD_CHR_AUTHORIZATION,  TD_CHR_CONTROL,           TD_CHR_CONTROL_STREAM};
    for (int i = 0; i < TD_CHR_COUNT; i++) {
        td_chr_t c = order[i];
        tandem_chr_uuid[c].u.type = BLE_UUID_TYPE_128;
        ypso_uuid_le(td_chr_uuid(c), tandem_chr_uuid[c].value);
        tandem_chrs[i] = (struct ble_gatt_chr_def){
            .uuid = &tandem_chr_uuid[c].u,
            .access_cb = tandem_access,
            .arg = (void *)(intptr_t)c,
            .flags = td_chr_writable(c) ? BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_NOTIFY
                                        : BLE_GATT_CHR_F_NOTIFY,
            .val_handle = &tandem_handle[c],
        };
    }
    tandem_ffe7_uuid.u.type = tandem_ffe8_uuid.u.type = BLE_UUID_TYPE_128;
    ypso_uuid_le("7b83ffe7-9f77-4e5c-8064-aae2c24838b9", tandem_ffe7_uuid.value);
    ypso_uuid_le("7b83ffe8-9f77-4e5c-8064-aae2c24838b9", tandem_ffe8_uuid.value);
    static const struct ble_gatt_chr_def dis_chrs[] = {
        {.uuid = &dis_manufacturer_uuid.u, .access_cb = tandem_dis_access, .arg = "Tandem Diabetes Care",
         .flags = BLE_GATT_CHR_F_READ},
        {.uuid = &dis_model_uuid.u, .access_cb = tandem_dis_access, .arg = "X2", .flags = BLE_GATT_CHR_F_READ},
        {.uuid = &dis_serial_uuid.u, .access_cb = tandem_dis_access, .arg = NULL, .flags = BLE_GATT_CHR_F_READ},
        {.uuid = &dis_software_uuid.u, .access_cb = tandem_dis_access, .arg = "3553172181",
         .flags = BLE_GATT_CHR_F_READ},
        {0},
    };
    static struct ble_gatt_chr_def fdfa_chrs[3];
    fdfa_chrs[0] = (struct ble_gatt_chr_def){
        .uuid = &tandem_ffe8_uuid.u,
        .access_cb = tandem_unused_access,
        .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY,
        .val_handle = &tandem_ffe8_handle,
    };
    fdfa_chrs[1] = (struct ble_gatt_chr_def){
        .uuid = &tandem_ffe7_uuid.u,
        .access_cb = tandem_unused_access,
        .flags = BLE_GATT_CHR_F_WRITE,
    };
    tandem_svcs[0] = (struct ble_gatt_svc_def){
        .type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &dis_svc_uuid.u, .characteristics = dis_chrs};
    tandem_svcs[1] = (struct ble_gatt_svc_def){
        .type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &tandem_svc_uuid.u, .characteristics = tandem_chrs};
    tandem_svcs[2] = (struct ble_gatt_svc_def){
        .type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &tandem_fdfa_uuid.u, .characteristics = fdfa_chrs};
}

static const struct ble_gatt_svc_def cgm_services[] = {
    {
        /* The apps subscribe with setNotifyValue: they take notifications
         * or indications alike, and notifications need no queueing here. */
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &dex_svc_uuid.u,
        .characteristics =
            (struct ble_gatt_chr_def[]){
                DEX_CHR(CGM_CHR_COMM, BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY),
                DEX_CHR(CGM_CHR_CONTROL, BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_INDICATE),
                DEX_CHR(CGM_CHR_AUTH, BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY |
                                          BLE_GATT_CHR_F_INDICATE),
                DEX_CHR(CGM_CHR_BACKFILL, BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY),
                {0},
            },
    },
    {0},
};

#define AIR_CHR(c, fl) \
    {.uuid = &air_chr_uuid[c].u, .access_cb = air_access, .arg = (void *)(intptr_t)(c), .flags = (fl), \
     .val_handle = &air_handle[c]}
#define AIR_READ BLE_GATT_CHR_F_READ
#define AIR_OPEN (BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_NOTIFY)
/* The record stream and control point: an encrypted link with an
 * authenticated (PIN) key, for writes and for turning notifications on. */
#define AIR_SECURE                                                                                   \
    (AIR_OPEN | BLE_GATT_CHR_F_WRITE_ENC | BLE_GATT_CHR_F_WRITE_AUTHEN | BLE_GATT_CHR_F_NOTIFY_INDICATE_ENC | \
     BLE_GATT_CHR_F_NOTIFY_INDICATE_AUTHEN)

static const struct ble_gatt_svc_def air_services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &air_svc_info.u,
        .characteristics =
            (struct ble_gatt_chr_def[]){
                AIR_CHR(AIR_CHR_INFO1, AIR_READ),
                AIR_CHR(AIR_CHR_MODEL, AIR_READ),
                AIR_CHR(AIR_CHR_SERIAL, AIR_READ),
                AIR_CHR(AIR_CHR_FW, AIR_READ),
                AIR_CHR(AIR_CHR_HW, AIR_READ),
                AIR_CHR(AIR_CHR_SW, AIR_READ),
                AIR_CHR(AIR_CHR_MANUFACTURER, AIR_READ),
                {0},
            },
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &air_svc_scan.u,
        .characteristics = (struct ble_gatt_chr_def[]){AIR_CHR(AIR_CHR_RECORDS, AIR_SECURE), {0}},
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &air_svc_ctl.u,
        .characteristics =
            (struct ble_gatt_chr_def[]){
                AIR_CHR(AIR_CHR_CONTROL, AIR_SECURE),
                AIR_CHR(AIR_CHR_HANDSHAKE, AIR_OPEN), /* C0 03 comes before the bond */
                {0},
            },
    },
    {0},
};

/* ---- advertising ------------------------------------------------------------ */

static int pod_gap_event(struct ble_gap_event *event, void *arg);
static int cgm_gap_event(struct ble_gap_event *event, void *arg);
static int medtrum_gap_event(struct ble_gap_event *event, void *arg);
static int tandem_gap_event(struct ble_gap_event *event, void *arg);

static const char *set_name(uint8_t instance)
{
    return instance == POD_INSTANCE ? (medtrum_mode  ? "Medtrum base"
                                       : ypso_mode   ? "YpsoPump"
                                       : tandem_mode ? "Tandem pump"
                                                     : "pod")
                                    : (cgm_adv_air ? "CareSens Air" : "Dexcom");
}

/* Every start and stop of a set is logged: which device, why. */
static void adv_stop(uint8_t instance, const char *why)
{
    if (ble_gap_ext_adv_active(instance)) {
        int rc = ble_gap_ext_adv_stop(instance);
        ESP_LOGI(TAG, "advertising: set %u (%s) off, %s%s", instance, set_name(instance), why,
                 rc ? " (stop failed)" : "");
    }
}

static adv_watch_t pump_watch, cgm_watch; /* adv_watch.c: ble_adv_watch, the sets' end events */

/* (Re)starts an advertising set with these fields, from addr (NULL: public). */
static void adv_start(uint8_t instance, const struct ble_hs_adv_fields *fields, const struct ble_hs_adv_fields *rsp,
                      const uint8_t *addr, ble_gap_event_fn *cb)
{
    if (ble_gap_ext_adv_active(instance)) {
        ble_gap_ext_adv_stop(instance); /* restarted with new contents: logged as on, below */
    }
    struct ble_gap_ext_adv_params params = {
        .connectable = 1,
        .scannable = 1,
        .legacy_pdu = 1,
        .itvl_min = 0x00f4, /* 152.5 ms, as the Go simulator */
        .itvl_max = 0x00f4,
        .channel_map = 0x07,
        .own_addr_type = addr ? BLE_OWN_ADDR_RANDOM : own_addr_type,
        .primary_phy = BLE_HCI_LE_PHY_1M,
        .secondary_phy = BLE_HCI_LE_PHY_1M,
        .tx_power = 127,
        .sid = instance,
    };
    int rc = ble_gap_ext_adv_configure(instance, &params, NULL, cb, NULL);
    if (rc == 0 && addr) {
        ble_addr_t a = {.type = BLE_ADDR_RANDOM};
        memcpy(a.val, addr, 6);
        rc = ble_gap_ext_adv_set_addr(instance, &a);
    }
    struct os_mbuf *d = NULL;
    if (rc == 0) {
        d = os_msys_get_pkthdr(BLE_HS_ADV_MAX_SZ, 0);
        rc = d ? ble_hs_adv_set_fields_mbuf(fields, d) : BLE_HS_ENOMEM;
        rc = rc == 0 ? ble_gap_ext_adv_set_data(instance, d) : (os_mbuf_free_chain(d), rc);
    }
    if (rc == 0) {
        d = os_msys_get_pkthdr(BLE_HS_ADV_MAX_SZ, 0);
        rc = d ? ble_hs_adv_set_fields_mbuf(rsp, d) : BLE_HS_ENOMEM;
        rc = rc == 0 ? ble_gap_ext_adv_rsp_set_data(instance, d) : (os_mbuf_free_chain(d), rc);
    }
    if (rc == 0) {
        rc = ble_gap_ext_adv_start(instance, 0, 0);
    }
    if (rc == 0 && addr) {
        /* Match it against the address a phone tries to connect to. */
        ESP_LOGI(TAG, "advertising: set %u (%s) on, from %02X:%02X:%02X:%02X:%02X:%02X", instance,
                 set_name(instance), addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);
    } else if (rc == 0) {
        ESP_LOGI(TAG, "advertising: set %u (%s) on, from the board's address", instance, set_name(instance));
    }
    if (rc != 0) {
        ESP_LOGE(TAG, "could not advertise (set %u): %d", instance, rc);
    }
}

static void pod_advertise_now(void)
{
    if (!synced || pod_conn != BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    static ble_uuid16_t uuids[9];
    static ble_uuid128_t o5_uuid;
    struct ble_hs_adv_fields fields = {0};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    if (ypso_mode) {
        /* "YpsoPump_<serial>", as the pump. */
        fields.name = (const uint8_t *)ypso_adv_name;
        fields.name_len = strlen(ypso_adv_name);
        fields.name_is_complete = 1;
        struct ble_hs_adv_fields rsp = {0};
        rsp.name = fields.name;
        rsp.name_len = fields.name_len;
        rsp.name_is_complete = 1;
        adv_start(POD_INSTANCE, &fields, &rsp, NULL, pod_gap_event);
        return;
    }

    xSemaphoreTake(adv_mu, portMAX_DELAY);
    if (adv_type == DASH_POD_O5) {
        /* One 128-bit UUID with the paired controller's id in it. */
        o5_uuid = (ble_uuid128_t)BLE_UUID128_INIT(0);
        dash_o5_advertised_uuid(adv_has_pdm_id ? adv_pdm_id : NULL, o5_uuid.value);
        fields.uuids128 = &o5_uuid;
        fields.num_uuids128 = 1;
        fields.uuids128_is_complete = 1;
    } else {
        uint16_t svc[9];
        dash_advertised_services(adv_has_id ? adv_id : NULL, adv_fault, adv_alerts, svc);
        for (int i = 0; i < 9; i++) {
            uuids[i] = (ble_uuid16_t)BLE_UUID16_INIT(0);
            uuids[i].value = svc[i];
        }
        fields.uuids16 = uuids;
        fields.num_uuids16 = 9;
        fields.uuids16_is_complete = 1;
    }
    xSemaphoreGive(adv_mu);

    struct ble_hs_adv_fields rsp = {0};
    rsp.name = (const uint8_t *)DASH_ADVERTISED_NAME;
    rsp.name_len = strlen(DASH_ADVERTISED_NAME);
    rsp.name_is_complete = 1;
    adv_start(POD_INSTANCE, &fields, &rsp, NULL, pod_gap_event);
}

static void cgm_advertise_now(void)
{
    xSemaphoreTake(adv_mu, portMAX_DELAY);
    bool air = cgm_adv_air;
    xSemaphoreGive(adv_mu);
    /* A Dexcom takes one link. The Air's own code says when there is room. */
    if (!synced || (!air && cgm_conn != BLE_HS_CONN_HANDLE_NONE)) {
        return;
    }
    xSemaphoreTake(adv_mu, portMAX_DELAY);
    bool on = cgm_adv_on;
    char name[16];
    uint8_t addr[6];
    strcpy(name, cgm_adv_name);
    memcpy(addr, cgm_adv_addr, 6);
    xSemaphoreGive(adv_mu);
    if (!on) {
        adv_stop(CGM_INSTANCE, "not wanted now");
        return;
    }
    if (air) {
        /* The scan service Juggluco filters on, and "CSAir " + 4 of the serial.
         * Both do not fit 31 bytes: the name goes in the scan response
         * (UNVERIFIED: a real Air's split is not known). */
        struct ble_hs_adv_fields fields = {0};
        fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
        fields.uuids128 = &air_svc_scan;
        fields.num_uuids128 = 1;
        fields.uuids128_is_complete = 1;
        struct ble_hs_adv_fields rsp = {0};
        rsp.name = (const uint8_t *)name;
        rsp.name_len = strlen(name);
        rsp.name_is_complete = 1;
        adv_start(CGM_INSTANCE, &fields, &rsp, addr, cgm_gap_event);
        return;
    }
    /* Like a Dexcom: the FEBC service and the name, in the advertisement. */
    struct ble_hs_adv_fields fields = {0};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids16 = &dex_adv_uuid;
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 1;
    fields.name = (const uint8_t *)name;
    fields.name_len = strlen(name);
    fields.name_is_complete = 1;
    struct ble_hs_adv_fields rsp = {0};
    rsp.name = (const uint8_t *)name;
    rsp.name_len = strlen(name);
    rsp.name_is_complete = 1;
    adv_start(CGM_INSTANCE, &fields, &rsp, addr, cgm_gap_event);
}

/* The Medtrum base: the app scans for the name "MT" and reads the base
 * serial, device type and version out of the manufacturer data. It replaces
 * the pod (they are mutually exclusive), so it uses the pod's advertising
 * instance. */
static void medtrum_advertise_now(void)
{
    if (!synced || medtrum_conn != BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    xSemaphoreTake(adv_mu, portMAX_DELAY);
    bool on = medtrum_adv_on;
    uint8_t sn[4];
    memcpy(sn, medtrum_adv_sn, 4);
    xSemaphoreGive(adv_mu);
    if (!on) {
        adv_stop(POD_INSTANCE, "not wanted now");
        return;
    }
    /* Manufacturer data: Medtrum's company id 0x4781, the serial (reversed),
     * then the device type and version. A real base sends this. */
    uint8_t mfg[8] = {0x81, 0x47, sn[0], sn[1], sn[2], sn[3], 0x01, 0x01};
    struct ble_hs_adv_fields fields = {0};
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.name = (const uint8_t *)"MT";
    fields.name_len = 2;
    fields.name_is_complete = 1;
    fields.mfg_data = mfg;
    fields.mfg_data_len = sizeof mfg;
    struct ble_hs_adv_fields rsp = {0};
    rsp.name = (const uint8_t *)"MT";
    rsp.name_len = 2;
    rsp.name_is_complete = 1;
    adv_start(POD_INSTANCE, &fields, &rsp, NULL, medtrum_gap_event);
}

/* The Tandem pump, as one advertises: its service, a transmit power, and its
 * manufacturer data (Tandem's company id 0x059d), whose last byte says
 * whether it is showing a pairing code; its name is in the scan response.
 * It takes the pod's advertising instance, as every pump does. */
static void tandem_advertise_now(void)
{
    if (!synced || tandem_conn != BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    xSemaphoreTake(adv_mu, portMAX_DELAY);
    bool set = tandem_adv_set;
    td_pairing_state_t state = tandem_adv_state;
    char name[24];
    strcpy(name, tandem_adv_name);
    xSemaphoreGive(adv_mu);
    if (!set) {
        return;
    }
    uint8_t mfg[5] = {0x9d, 0x05};
    td_manufacturer_data(state, mfg + 2);
    struct ble_hs_adv_fields fields = {0};
    fields.flags = (state == TD_NOT_DISCOVERABLE ? 0 : BLE_HS_ADV_F_DISC_GEN) | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.uuids16 = &tandem_svc_uuid;
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 0;
    fields.tx_pwr_lvl_is_present = 1;
    fields.tx_pwr_lvl = 4;
    fields.mfg_data = mfg;
    fields.mfg_data_len = sizeof mfg;
    struct ble_hs_adv_fields rsp = {0};
    rsp.name = (const uint8_t *)name;
    rsp.name_len = (uint8_t)strlen(name);
    rsp.name_is_complete = 1;
    adv_start(POD_INSTANCE, &fields, &rsp, NULL, tandem_gap_event);
}

/* ---- connections -------------------------------------------------------------- */

/* Pairing differs per link, and NimBLE reads it from ble_hs_cfg when the
 * phone asks to pair (just after connecting). A YpsoPump shows a 6-digit
 * passkey that the person types on the phone (passkey entry, MITM); a
 * Dexcom has no screen and bonds Just Works. */
static void security_for(bool pump_link)
{
    bool display = pump_link && ypso_mode;
    ble_hs_cfg.sm_io_cap = display ? BLE_HS_IO_DISPLAY_ONLY : BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_mitm = display;
    /* The pump's Pairing Response, from a phone's capture (rockit
     * docs/ble-pair.md): it gives only its long-term key and asks for the
     * central's identity (initiator 0x02, responder 0x01). */
    ble_hs_cfg.sm_our_key_dist = display ? BLE_SM_PAIR_KEY_DIST_ENC : BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = display ? BLE_SM_PAIR_KEY_DIST_ID : BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
}

/* A CareSens Air has no screen either, but a PIN printed on its box: the
 * central types it (passkey entry, MITM), and the sim injects it as a fixed
 * passkey. Keys both ways. LE legacy pairing, as the rest of the board
 * (UNVERIFIED: whether a real Air uses Secure Connections is not known). */
static void security_air(void)
{
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_DISPLAY_ONLY;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
}

/* ---- one bond store, two devices --------------------------------------------------------
 *
 * The board is two Bluetooth devices, the pump and the CGM, but NimBLE keeps
 * one bond per remote device, found by its address alone. A watch bonded to
 * both (the pump by passkey, the G6 Just Works) would have one bond replace
 * the other, and NimBLE refuses to replace a passkey bond with a weaker one.
 * So the CGM's bonds are kept under the remote address with a mark in its
 * type byte: the store holds both, and each link finds its own. Which device
 * a lookup is for: the link to that remote device that is not yet encrypted
 * (pairing and reconnecting both happen there), else the only link to it. */
#define CGM_NS BOND_CGM_NS
static int store_ns_force = -1; /* -1: from the links; 0: the pump's; 1: the CGM's */

static bool conn_peer(uint16_t conn, const ble_addr_t *a, bool *encrypted)
{
    struct ble_gap_conn_desc d;
    if (conn == BLE_HS_CONN_HANDLE_NONE || ble_gap_conn_find(conn, &d) != 0) {
        return false;
    }
    *encrypted = d.sec_state.encrypted;
    return ble_addr_cmp(&d.peer_id_addr, a) == 0 || ble_addr_cmp(&d.peer_ota_addr, a) == 0;
}

static bool for_cgm(const ble_addr_t *a)
{
    if (store_ns_force >= 0) {
        return store_ns_force == 1;
    }
    bool pe = false, ce = false, ce2 = false;
    bool p = conn_peer(pod_conn, a, &pe), c = conn_peer(cgm_conns[0], a, &ce);
    if (!c && conn_peer(cgm_conns[1], a, &ce2)) {
        c = true;
        ce = ce2;
    }
    if (p && c) {
        return !ce && pe; /* both: the one still being secured */
    }
    return c;
}

static bool keyed(int t)
{
    return t == BLE_STORE_OBJ_TYPE_OUR_SEC || t == BLE_STORE_OBJ_TYPE_PEER_SEC || t == BLE_STORE_OBJ_TYPE_CCCD;
}

static ble_addr_t *key_addr(int t, union ble_store_key *k)
{
    return t == BLE_STORE_OBJ_TYPE_CCCD ? &k->cccd.peer_addr : &k->sec.peer_addr;
}

static ble_addr_t *val_addr(int t, union ble_store_value *v)
{
    return t == BLE_STORE_OBJ_TYPE_CCCD ? &v->cccd.peer_addr : &v->sec.peer_addr;
}

static int split_read(int t, const union ble_store_key *key, union ble_store_value *val)
{
    if (!keyed(t)) {
        return ble_store_config_read(t, key, val);
    }
    union ble_store_key k = *key;
    ble_addr_t *a = key_addr(t, &k);
    if (ble_addr_cmp(a, BLE_ADDR_ANY) != 0 && for_cgm(a)) {
        a->type |= CGM_NS;
    }
    int rc = ble_store_config_read(t, &k, val);
    if (t != BLE_STORE_OBJ_TYPE_CCCD && ble_addr_cmp(key_addr(t, (union ble_store_key *)key), BLE_ADDR_ANY) != 0) {
        ESP_LOGI(TAG, "bond lookup (%s) for ..%02X in the %s's: %s%s", t == BLE_STORE_OBJ_TYPE_OUR_SEC ? "ours" : "theirs",
                 a->val[0], (a->type & CGM_NS) ? "CGM" : "pump", rc == 0 ? "found" : "none",
                 rc == 0 && val->sec.authenticated ? ", authenticated" : "");
    }
    if (rc == 0) {
        val_addr(t, val)->type &= ~CGM_NS;
    }
    return rc;
}

static int split_write(int t, const union ble_store_value *val)
{
    if (!keyed(t)) {
        return ble_store_config_write(t, val);
    }
    union ble_store_value v = *val;
    ble_addr_t *a = val_addr(t, &v);
    if (for_cgm(a)) {
        a->type |= CGM_NS;
    }
    if (t != BLE_STORE_OBJ_TYPE_CCCD) {
        ESP_LOGI(TAG, "bond kept (%s) for ..%02X in the %s's", t == BLE_STORE_OBJ_TYPE_OUR_SEC ? "ours" : "theirs",
                 a->val[0], (a->type & CGM_NS) ? "CGM" : "pump");
    }
    return ble_store_config_write(t, &v);
}

static int split_delete(int t, const union ble_store_key *key)
{
    if (!keyed(t)) {
        return ble_store_config_delete(t, key);
    }
    union ble_store_key k = *key;
    ble_addr_t *a = key_addr(t, &k);
    if (ble_addr_cmp(a, BLE_ADDR_ANY) != 0 && for_cgm(a)) {
        a->type |= CGM_NS;
    }
    return ble_store_config_delete(t, &k);
}

/* Like the real pump: bonds with up to 5 devices, the oldest forgotten when a
 * sixth pairs (the CGM's bonds are its own and not counted here). */
#define YPSO_MAX_PEERS 5

static void ypso_note_peer(uint16_t conn)
{
    struct ble_gap_conn_desc d;
    if (ble_gap_conn_find(conn, &d) != 0 || !d.sec_state.bonded) {
        return;
    }
    uint8_t list[7 * (YPSO_MAX_PEERS + 1)];
    size_t n = store_load_ypso_peers(list, 7 * YPSO_MAX_PEERS) / 7;
    uint8_t me[7] = {d.peer_id_addr.type};
    memcpy(me + 1, d.peer_id_addr.val, 6);
    for (size_t i = 0; i < n; i++) {
        if (memcmp(list + 7 * i, me, 7) == 0) { /* known: move it to the newest */
            memmove(list + 7 * i, list + 7 * (i + 1), 7 * (n - i - 1));
            n--;
            break;
        }
    }
    memcpy(list + 7 * n++, me, 7);
    while (n > YPSO_MAX_PEERS) {
        ble_addr_t old = {.type = list[0]};
        memcpy(old.val, list + 1, 6);
        store_ns_force = 0; /* the pump's bond only */
        ble_store_util_delete_peer(&old);
        store_ns_force = -1;
        ESP_LOGI(TAG, "a sixth device bonded: the oldest bond forgotten");
        memmove(list, list + 7, 7 * --n);
    }
    store_save_ypso_peers(list, 7 * n);
    ESP_LOGI(TAG, "YpsoPump bonded devices: %u of %d", (unsigned)n, YPSO_MAX_PEERS);
}

/* Whether a connect event leaves a link up. NimBLE reports a peripheral's
 * connection only after reading the central's features, with that read's
 * status: a non-zero one other than the three that mean the controller tore
 * the link down (0x3E, 0x08, 0x22) still has the link up (NimBLE's own
 * comment). Bench 2026-12-10: an nRF52840 central (SoftDevice S140 7.3.0)
 * answers the features read with 0x1A (unsupported remote feature), and every
 * link it made was dropped as "did not come up". */
static bool connect_up(const struct ble_gap_event *event)
{
    int st = event->connect.status;
    if (st == 0) {
        return true;
    }
    if (st == BLE_ERR_CONN_ESTABLISHMENT || st == BLE_ERR_CONN_SPVN_TMO || st == BLE_ERR_LMP_LL_RSP_TMO ||
        st == BLE_HS_HCI_ERR(BLE_ERR_CONN_ESTABLISHMENT) || st == BLE_HS_HCI_ERR(BLE_ERR_CONN_SPVN_TMO) ||
        st == BLE_HS_HCI_ERR(BLE_ERR_LMP_LL_RSP_TMO) || st == BLE_HS_ETIMEOUT || st == BLE_HS_EAPP) {
        return false;
    }
    struct ble_gap_conn_desc d;
    if (ble_gap_conn_find(event->connect.conn_handle, &d) != 0) {
        return false;
    }
    ESP_LOGW(TAG, "link %u is up though its connect status is %d (the central's features read): kept",
             event->connect.conn_handle, st);
    return true;
}

/* When a link is up. A peripheral's link is up at the central's CONNECT_IND,
 * and the central may use it at once: an nRF52840 (SoftDevice S140) asks for
 * the ATT MTU, a bonded central starts encryption. NimBLE tells the
 * application only after reading the central's version and features
 * (60-150 ms), and with CONFIG_BT_NIMBLE_DEFER_CONN_EVENTS_UNTIL_CONNECT it
 * held every ATT request and GAP event of that time until then, and threw
 * them away when the read's status was not 0 (bench 2026-12-10: 0x1A from
 * that nRF52840; its MTU request was never answered). So the option is off
 * (sdkconfig.defaults): requests are answered as they come, as a real
 * peripheral does, and each device takes its link up at the first news of
 * it, the end of its advertising set (reason 0, with the link's handle,
 * which comes before any of the link's traffic), or else the connect event. */
#if CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE < 8192
#error "CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE must be 8192 or more (sdkconfig.defaults): delete sdkconfig and build again"
#endif
#if CONFIG_BT_NIMBLE_DEFER_CONN_EVENTS_UNTIL_CONNECT
#error "CONFIG_BT_NIMBLE_DEFER_CONN_EVENTS_UNTIL_CONNECT must be off (sdkconfig.defaults): delete sdkconfig and build again"
#endif

static bool link_exists(uint16_t h)
{
    struct ble_gap_conn_desc d;
    return h != BLE_HS_CONN_HANDLE_NONE && ble_gap_conn_find(h, &d) == 0;
}

/* A set ended for a link (reason 0): its handle, if the link is up. */
static uint16_t adv_link(const struct ble_gap_event *event)
{
    return event->adv_complete.reason == 0 && link_exists(event->adv_complete.conn_handle)
               ? event->adv_complete.conn_handle
               : BLE_HS_CONN_HANDLE_NONE;
}

/* A phone pairing again over a pump bond kept here. NimBLE goes on only once
 * the old bond is gone, but an attempt nobody finishes (Android re-pairs by
 * itself after one failed encryption; no one types the passkey) must not cost
 * the bond the phone still holds. So the old bond is kept aside and written
 * back if the new pairing fails or the link closes first; a real pump keeps
 * its bond unless a new pairing completes. */
typedef struct {
    bool held;
    uint16_t conn;
    int ns; /* store namespace: 0 the pump's, 1 the CGM's */
    bool has_ours, has_theirs;
    struct ble_store_value_sec ours, theirs;
} repair_t;

static repair_t pump_repair, cgm_repair;

static void repair_begin(repair_t *r, int ns, uint16_t conn, const ble_addr_t *peer)
{
    union ble_store_key k = {0};
    k.sec.peer_addr = *peer;
    memset(r, 0, sizeof *r);
    r->ns = ns;
    store_ns_force = ns; /* this device's bonds only */
    r->has_ours = ble_store_read_our_sec(&k.sec, &r->ours) == 0;
    r->has_theirs = ble_store_read_peer_sec(&k.sec, &r->theirs) == 0;
    ble_store_util_delete_peer(peer);
    store_ns_force = -1;
    r->held = r->has_ours || r->has_theirs;
    r->conn = conn;
}

/* The new pairing ended: kept (ok) or the old bond written back. Returns
 * whether a bond was held for this link. */
static bool repair_end(repair_t *r, uint16_t conn, bool ok)
{
    if (!r->held || r->conn != conn) {
        return false;
    }
    r->held = false;
    if (ok) {
        return true;
    }
    store_ns_force = r->ns;
    if (r->has_ours) {
        ble_store_write_our_sec(&r->ours);
    }
    if (r->has_theirs) {
        ble_store_write_peer_sec(&r->theirs);
    }
    store_ns_force = -1;
    if (r->has_theirs && r->theirs.irk_present) {
        ble_hs_pvcy_add_entry(r->theirs.peer_addr.val, r->theirs.peer_addr.type, r->theirs.irk);
    }
    return true;
}

static void pump_repair_begin(uint16_t conn, const ble_addr_t *peer)
{
    repair_begin(&pump_repair, 0, conn, peer);
    ESP_LOGI(TAG, "a phone pairs with the pump again: its old bond kept aside until the new one completes");
}

static void pump_repair_end(uint16_t conn, bool ok)
{
    if (repair_end(&pump_repair, conn, ok)) {
        if (ok) {
            ESP_LOGI(TAG, "the new pump bond completed: the old one stays forgotten");
        } else {
            ESP_LOGI(TAG, "the new pump pairing did not complete: the old bond is back");
        }
    }
}

/* The CGM's: a central bonded to the simulated Air pairs again. Its old
 * keys stay aside until the Air's rules accept the new pairing (air.c): a
 * pairing that fails, is refused after the PIN, or is left unfinished gives
 * the central back the bond it had. */
static void cgm_repair_end(uint16_t conn, bool ok)
{
    if (repair_end(&cgm_repair, conn, ok)) {
        if (ok) {
            ESP_LOGI(TAG, "the new CGM bond completed: the old one stays forgotten");
        } else {
            ESP_LOGI(TAG, "the new CGM pairing did not complete: the old bond is back");
        }
    }
}

static void pod_link_up(uint16_t h)
{
    if (pod_conn == h || !link_exists(h)) {
        return; /* taken up already, from its set's end, or gone */
    }
    pod_conn = h;
    security_for(true);
    ESP_LOGI(TAG, "phone connected to the %s", ypso_mode ? "YpsoPump" : "pod");
    if (ypso_mode) {
        ypso_app_on_connect();
    } else {
        push(DASH_EV_CONNECTED, NULL, 0);
    }
}

static int pod_gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (connect_up(event)) {
            pod_link_up(event->connect.conn_handle);
        } else if (pod_conn != event->connect.conn_handle) {
            ESP_LOGW(TAG, "a connection to the %s did not come up (status %d)", ypso_mode ? "YpsoPump" : "pod",
                     event->connect.status);
            pod_advertise_now();
        } /* else taken up already: its disconnect event follows */
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "phone disconnected from the %s (reason 0x%x)", ypso_mode ? "YpsoPump" : "pod",
                 event->disconnect.reason);
        pump_repair_end(event->disconnect.conn.conn_handle, false);
        pod_conn = BLE_HS_CONN_HANDLE_NONE;
        passkey_shown = -1;
        if (ypso_mode) {
            ypso_app_on_disconnect();
        } else {
            push(DASH_EV_DISCONNECTED, NULL, 0);
        }
        pod_advertise_now();
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        /* Reason 0: a central connected, and this is the first news of its
         * link (its connect event comes after the remote-features read):
         * taken up now (link_exists). Not advertised again beside it; the
         * disconnect starts the set again, the watch if no link came. */
        if (adv_link(event) != BLE_HS_CONN_HANDLE_NONE) {
            pod_link_up(adv_link(event));
        }
        if (adv_watch_ended(&pump_watch, event->adv_complete.reason) && pod_conn == BLE_HS_CONN_HANDLE_NONE) {
            pod_advertise_now();
        }
        break;
    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "pump link MTU %u", event->mtu.value);
        break;
    case BLE_GAP_EVENT_ENC_CHANGE:
        ESP_LOGI(TAG, "pump link encryption %s (status %d)", event->enc_change.status == 0 ? "on" : "failed",
                 event->enc_change.status);
        passkey_shown = -1;
        pump_repair_end(event->enc_change.conn_handle, event->enc_change.status == 0);
        if (event->enc_change.status == 0) {
            struct ble_gap_conn_desc d;
            if (ble_gap_conn_find(event->enc_change.conn_handle, &d) == 0) {
                ESP_LOGI(TAG, "pump link security: authenticated %d, bonded %d, key %u bytes, device ..%02X",
                         d.sec_state.authenticated, d.sec_state.bonded, (unsigned)d.sec_state.key_size,
                         d.peer_id_addr.val[0]);
            }
        }
        if (ypso_mode && event->enc_change.status == 0) {
            ypso_note_peer(event->enc_change.conn_handle);
        }
        break;
    case BLE_GAP_EVENT_PASSKEY_ACTION:
        if (event->passkey.params.action == BLE_SM_IOACT_DISP) {
            struct ble_sm_io io = {.action = BLE_SM_IOACT_DISP};
            uint32_t r;
            dash_random((uint8_t *)&r, sizeof r);
            io.passkey = r % 1000000;
            passkey_shown = (int32_t)io.passkey;
            ESP_LOGW(TAG, "pairing passkey %06u: type it on the phone (also on the panel)", (unsigned)io.passkey);
            ble_sm_inject_io(event->passkey.conn_handle, &io);
        } else {
            ESP_LOGW(TAG, "pairing asked for action %d, which a YpsoPump does not do", event->passkey.params.action);
        }
        break;
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        /* The phone pairs again over its kept bond: the old one aside until
         * the new pairing completes (pump_repair_begin). */
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
            pump_repair_begin(event->repeat_pairing.conn_handle, &desc.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == cmd_handle || event->subscribe.attr_handle == data_handle ||
            event->subscribe.attr_handle == o5_data_handle) {
            ESP_LOGI(TAG, "%s notifications %s", event->subscribe.attr_handle == cmd_handle ? "CMD" : "DATA",
                     event->subscribe.cur_notify ? "on" : "off");
        } else if (ypso_mode) {
            ESP_LOGI(TAG, "pump link: notifications on handle %u %s", event->subscribe.attr_handle,
                     event->subscribe.cur_notify || event->subscribe.cur_indicate ? "on" : "off");
        }
        break;
    default:
        if (ypso_mode) {
            ESP_LOGI(TAG, "pump link event %d", event->type);
        }
        break;
    }
    return 0;
}

static air_peer_t air_peer(const ble_addr_t *a)
{
    air_peer_t p = {.type = (uint8_t)(a->type & 1)};
    memcpy(p.val, a->val, 6);
    return p;
}

/* The Air's link events, slot by slot (air.c decides; this does the radio). */
static void air_gap_event(struct ble_gap_event *event)
{
    struct ble_gap_conn_desc d;
    int slot;
    switch (event->type) {
    case BLE_GAP_EVENT_PASSKEY_ACTION: {
        slot = cgm_slot(event->passkey.conn_handle);
        uint32_t pin = 0;
        if (slot < 0 || event->passkey.params.action != BLE_SM_IOACT_DISP) {
            ESP_LOGW(TAG, "CareSens Air: pairing asked for action %d, which it does not do",
                     event->passkey.params.action);
        } else if (air_app_may_pair(slot, &pin)) {
            struct ble_sm_io io = {.action = BLE_SM_IOACT_DISP, .passkey = pin};
            ESP_LOGW(TAG, "CareSens Air pairing: the PIN %06u (on the panel) is the passkey", (unsigned)pin);
            ble_sm_inject_io(event->passkey.conn_handle, &io);
        } else {
            ESP_LOGW(TAG, "CareSens Air: pairing refused (bond slot rules): hanging up");
            ble_gap_terminate(event->passkey.conn_handle, BLE_ERR_AUTH_FAIL);
        }
        break;
    }
    case BLE_GAP_EVENT_ENC_CHANGE:
        slot = cgm_slot(event->enc_change.conn_handle);
        if (slot < 0) {
            break;
        }
        if (event->enc_change.status != 0) {
            /* 0x206 (key missing) and the like: the central's keys are not
             * this sensor's. It may pair again: that is a device change. */
            ESP_LOGW(TAG, "CareSens Air link %d: encryption failed (%d): the central must pair again", slot,
                     event->enc_change.status);
            cgm_repair_end(event->enc_change.conn_handle, false);
        } else if (ble_gap_conn_find(event->enc_change.conn_handle, &d) == 0) {
            air_peer_t id = air_peer(&d.peer_id_addr);
            bool kept = air_app_on_encrypted(slot, &id, d.sec_state.authenticated);
            cgm_repair_end(event->enc_change.conn_handle, kept);
        }
        break;
    case BLE_GAP_EVENT_MTU:
        slot = cgm_slot(event->mtu.conn_handle);
        ESP_LOGI(TAG, "CareSens Air link %d: MTU %u", slot, event->mtu.value);
        if (slot >= 0) {
            air_app_on_mtu(slot, event->mtu.value);
        }
        break;
    case BLE_GAP_EVENT_SUBSCRIBE:
        slot = cgm_slot(event->subscribe.conn_handle);
        for (int c = 0; slot >= 0 && c < AIR_CHR_COUNT; c++) {
            if (event->subscribe.attr_handle == air_handle[c]) {
                air_app_on_subscribe(slot, (air_chr_t)c, event->subscribe.cur_notify || event->subscribe.cur_indicate);
            }
        }
        break;
    default:
        break;
    }
}

/* A central's link to the CGM is up (see link_exists): a slot for it. */
static void cgm_link_up(uint16_t h, bool air)
{
    if (cgm_slot(h) >= 0 || !link_exists(h)) {
        return; /* taken up already, from its set's end, or gone */
    }
    int slot = -1;
    for (int i = 0; i < (air ? AIR_CONNS : 1); i++) {
        if (cgm_conns[i] == BLE_HS_CONN_HANDLE_NONE) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        ESP_LOGW(TAG, "a central connected to the CGM with no link free: hanging up");
        ble_gap_terminate(h, BLE_ERR_REM_USER_CONN_TERM);
        return;
    }
    cgm_conns[slot] = h;
    if (air) {
        struct ble_gap_conn_desc d;
        security_air();
        air_peer_t p = {0};
        bool found = ble_gap_conn_find(h, &d) == 0;
        if (found) {
            p = air_peer(&d.peer_ota_addr);
        }
        if (!air_app_on_connect(slot, &p)) {
            ble_gap_terminate(h, BLE_ERR_REM_USER_CONN_TERM);
        } else if (found && ble_addr_cmp(&d.peer_id_addr, &d.peer_ota_addr) != 0) {
            /* A private address the controller resolved with a kept IRK: the
             * bond rules see that central's identity before any pairing. */
            air_peer_t id = air_peer(&d.peer_id_addr);
            air_app_on_identity(slot, &id);
        }
        return;
    }
    security_for(false);
    ESP_LOGI(TAG, "CGM link security config: io %u, mitm %u, sc %u, sc_only %u, level %u, bonding %u",
             ble_hs_cfg.sm_io_cap, ble_hs_cfg.sm_mitm, ble_hs_cfg.sm_sc, ble_hs_cfg.sm_sc_only,
             ble_hs_cfg.sm_sec_lvl, ble_hs_cfg.sm_bonding);
    cgm_app_on_connect();
}

static int cgm_gap_event(struct ble_gap_event *event, void *arg)
{
    bool air = cgm_app_is_air();
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (connect_up(event)) {
            cgm_link_up(event->connect.conn_handle, air);
        } else if (cgm_slot(event->connect.conn_handle) < 0) {
            ESP_LOGW(TAG, "a connection to the CGM did not come up (status %d)", event->connect.status);
            cgm_advertise_now();
        } /* else taken up already: its disconnect event follows */
        break;
    case BLE_GAP_EVENT_ENC_CHANGE:
        /* 0x205 later means the device's key is not the one kept here: it must pair again. */
        ESP_LOGI(TAG, "CGM link encryption %s (status %d)", event->enc_change.status == 0 ? "on" : "failed",
                 event->enc_change.status);
        if (air) {
            air_gap_event(event);
        }
        break;
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        /* A device bonded to the CGM pairs again (its key was lost): forget the
         * CGM's old bond for it, never its pump bond, and go on. (For an Air,
         * air.c then decides whether the new pairing may keep the slot.) */
        struct ble_gap_conn_desc desc;
        int rs = cgm_slot(event->repeat_pairing.conn_handle);
        if (air && rs >= 0 && !air_app_pair_allowed(rs)) {
            /* The rules refuse this pairing: keep the central's keys (the
             * bond stays as it was) and end the link. */
            ESP_LOGW(TAG, "CareSens Air: pairing again refused (bond slot rules): keys kept, hanging up");
            ble_gap_terminate(event->repeat_pairing.conn_handle, BLE_ERR_AUTH_FAIL);
            return BLE_GAP_REPEAT_PAIRING_IGNORE;
        }
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
            repair_begin(&cgm_repair, 1, event->repeat_pairing.conn_handle, &desc.peer_id_addr);
        }
        ESP_LOGI(TAG, "a device pairs with the CGM again: its old CGM bond kept aside until the new one is accepted");
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    case BLE_GAP_EVENT_ADV_COMPLETE:
        /* Reason 0: a central connected (its connect event comes after the
         * remote-features read, if the link comes up at all). Anything else
         * (29: a pairing changed the controller's address list, which stops
         * every set; reported once that is over): no link is coming, so on
         * again at once (the watch retries if this start fails). */
        ESP_LOGI(TAG, "CGM advertising ended (reason %d, link %u)", event->adv_complete.reason,
                 event->adv_complete.conn_handle);
        if (adv_link(event) != BLE_HS_CONN_HANDLE_NONE) {
            cgm_link_up(adv_link(event), air);
        }
        if (adv_watch_ended(&cgm_watch, event->adv_complete.reason)) {
            ESP_LOGI(TAG, "advertising: set 1 (%s) on again after reason %d", set_name(CGM_INSTANCE),
                     event->adv_complete.reason);
            cgm_advertise_now();
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT: {
        int slot = cgm_slot(event->disconnect.conn.conn_handle);
        if (slot < 0) {
            ESP_LOGW(TAG, "a CGM link that never came up closed (reason 0x%x)", event->disconnect.reason);
        } else {
            ESP_LOGI(TAG, "CGM link %d closed (reason 0x%x)", slot, event->disconnect.reason);
        }
        cgm_repair_end(event->disconnect.conn.conn_handle, false);
        if (slot >= 0) {
            cgm_conns[slot] = BLE_HS_CONN_HANDLE_NONE;
        }
        if (air) {
            air_app_on_disconnect(slot); /* advertises again on its next tick */
        } else {
            cgm_app_on_disconnect(); /* may advertise again */
        }
        break;
    }
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (air) {
            air_gap_event(event);
            break;
        }
        for (int c = 0; c < CGM_CHR_COUNT; c++) {
            if (event->subscribe.attr_handle == dex_handle[c]) {
                cgm_app_on_subscribe((cgm_chr_t)c, event->subscribe.cur_notify || event->subscribe.cur_indicate);
            }
        }
        break;
    case BLE_GAP_EVENT_PASSKEY_ACTION:
    case BLE_GAP_EVENT_MTU:
        if (air) {
            air_gap_event(event);
        }
        break;
    default:
        break;
    }
    return 0;
}

static void medtrum_link_up(uint16_t h)
{
    if (medtrum_conn == h || !link_exists(h)) {
        return; /* taken up already, from its set's end, or gone */
    }
    medtrum_conn = h;
    ESP_LOGI(TAG, "phone connected to the Medtrum base");
    push_medtrum(MEDTRUM_EV_CONNECTED, NULL, 0);
}

static int medtrum_gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (connect_up(event)) {
            medtrum_link_up(event->connect.conn_handle);
        } else if (medtrum_conn != event->connect.conn_handle) {
            medtrum_advertise_now();
        } /* else taken up already: its disconnect event follows */
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "phone disconnected from the Medtrum base (reason 0x%x)", event->disconnect.reason);
        medtrum_conn = BLE_HS_CONN_HANDLE_NONE;
        medtrum_status_notify = false;
        push_medtrum(MEDTRUM_EV_DISCONNECTED, NULL, 0);
        medtrum_advertise_now();
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        if (adv_link(event) != BLE_HS_CONN_HANDLE_NONE) {
            medtrum_link_up(adv_link(event));
        }
        if (adv_watch_ended(&pump_watch, event->adv_complete.reason) && medtrum_conn == BLE_HS_CONN_HANDLE_NONE) {
            medtrum_advertise_now(); /* not for reason 0: see the pod's */
        }
        break;
    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "Medtrum link MTU %u", event->mtu.value);
        break;
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == medtrum_read_handle) {
            medtrum_status_notify = event->subscribe.cur_notify || event->subscribe.cur_indicate;
            ESP_LOGI(TAG, "Medtrum status notifications %s", medtrum_status_notify ? "on" : "off");
        }
        break;
    default:
        break;
    }
    return 0;
}

/* The host gives the controller every bonded peer's IRK as it starts, so
 * that it can resolve their private addresses. It reads the plain store, in
 * which the CGM's peers carry the CGM mark in their address type, and the
 * controller refuses those ("failed to configure restored IRK"). Without
 * them, a phone bonded to the CGM is not recognised after a restart and must
 * pair again: for a CareSens Air, a device change. So restore them here,
 * unmarked. */
static void restore_cgm_irks(void)
{
    static bond_irk_t all[MYNEWT_VAL(BLE_STORE_MAX_BONDS)], pick[MYNEWT_VAL(BLE_STORE_MAX_BONDS)];
    size_t n = 0;
    for (int idx = 0; n < sizeof all / sizeof all[0]; idx++) {
        union ble_store_key k = {0};
        k.sec.peer_addr = *BLE_ADDR_ANY;
        k.sec.idx = idx;
        union ble_store_value v;
        if (ble_store_config_read(BLE_STORE_OBJ_TYPE_PEER_SEC, &k, &v) != 0) {
            break;
        }
        all[n].addr.type = v.sec.peer_addr.type;
        memcpy(all[n].addr.val, v.sec.peer_addr.val, 6);
        all[n].irk_present = v.sec.irk_present;
        memcpy(all[n].irk, v.sec.irk, 16);
        n++;
    }
    size_t m = bond_cgm_irks(all, n, pick, sizeof pick / sizeof pick[0]);
    int ok = 0;
    for (size_t i = 0; i < m; i++) {
        ok += ble_hs_pvcy_add_entry(pick[i].addr.val, pick[i].addr.type, pick[i].irk) == 0;
    }
    if (m) {
        ESP_LOGI(TAG, "CGM bonds: %d of %u IRKs restored to the controller (the host's own restore skips them)", ok,
                 (unsigned)m);
    }
}

static void tandem_link_up(uint16_t h)
{
    if (tandem_conn == h || !link_exists(h)) {
        return; /* taken up already, from its set's end, or gone */
    }
    tandem_conn = h;
    security_for(true);
    ESP_LOGI(TAG, "phone connected to the Tandem pump");
    push_tandem(TANDEM_EV_CONNECTED, 0, ble_att_mtu(tandem_conn), NULL, 0);
}

static int tandem_gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (connect_up(event)) {
            tandem_link_up(event->connect.conn_handle);
        } else if (tandem_conn != event->connect.conn_handle) {
            ESP_LOGW(TAG, "a connection to the Tandem pump did not come up (status %d)", event->connect.status);
            tandem_advertise_now();
        } /* else taken up already: its disconnect event follows */
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "phone disconnected from the Tandem pump (reason 0x%x)", event->disconnect.reason);
        tandem_conn = BLE_HS_CONN_HANDLE_NONE;
        push_tandem(TANDEM_EV_DISCONNECTED, 0, 0, NULL, 0);
        tandem_advertise_now();
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        if (adv_link(event) != BLE_HS_CONN_HANDLE_NONE) {
            tandem_link_up(adv_link(event));
        }
        if (adv_watch_ended(&pump_watch, event->adv_complete.reason) && tandem_conn == BLE_HS_CONN_HANDLE_NONE) {
            tandem_advertise_now(); /* not for reason 0: see the pod's */
        }
        break;
    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "Tandem link MTU %u", event->mtu.value);
        push_tandem(TANDEM_EV_MTU, 0, event->mtu.value, NULL, 0);
        break;
    case BLE_GAP_EVENT_SUBSCRIBE:
        for (int c = 0; c < TD_CHR_COUNT; c++) {
            if (event->subscribe.attr_handle == tandem_handle[c]) {
                push_tandem(TANDEM_EV_SUBSCRIBE, (uint8_t)c, event->subscribe.cur_notify || event->subscribe.cur_indicate,
                            NULL, 0);
            }
        }
        break;
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        /* A phone that forgot its bond: forget ours and pair again. */
        struct ble_gap_conn_desc d;
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &d) == 0) {
            ble_store_util_delete_peer(&d.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    default:
        break;
    }
    return 0;
}

/* Diagnostics (bench, 2026-12-05: every connect to the Air failed with 0x3E
 * and the board logged nothing). A listener sees every GAP event the host
 * raises, for any set and any link, before the per-set callbacks: if a
 * connect attempt leaves no line here, the host never heard of it, and the
 * controller never took the CONNECT_IND. */
static struct ble_gap_event_listener gap_listener;

static int gap_listen(struct ble_gap_event *e, void *arg)
{
    switch (e->type) {
    case BLE_GAP_EVENT_CONNECT:
        ESP_LOGI(TAG, "gap: connect, link %u, status %d", e->connect.conn_handle, e->connect.status);
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "gap: disconnect, link %u, reason 0x%x", e->disconnect.conn.conn_handle, e->disconnect.reason);
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        ESP_LOGI(TAG, "gap: advertising set %u ended, reason %d, link %u", e->adv_complete.instance,
                 e->adv_complete.reason, e->adv_complete.conn_handle);
        break;
    case BLE_GAP_EVENT_ENC_CHANGE:
        ESP_LOGI(TAG, "gap: encryption, link %u, status %d", e->enc_change.conn_handle, e->enc_change.status);
        break;
    default:
        break;
    }
    return 0;
}

/* Once a second (cgm_app): a set that is wanted, has nothing connected on it
 * and went off (a link that never came up ends it with no connect event) is
 * started again after a short grace (adv_watch.c). Every pump and CGM kind.
 *
 * What this cannot change: the controller (ESP32-S3, RivieraWaves link layer,
 * r_llm_is_dev_connected in ROM) takes one link per central device. A phone
 * linked to the pump cannot link to the CGM at the same moment, nor the
 * other way round: its CONNECT_IND is dropped and its connect times out
 * (0x3E). Two different centrals (a phone and a watch) are not affected. */
void ble_adv_watch(int64_t now)
{
    if (!synced) {
        return;
    }
    xSemaphoreTake(adv_mu, portMAX_DELAY);
    bool cgm_on = cgm_adv_on, air = cgm_adv_air, med_on = medtrum_adv_on, td_set = tandem_adv_set;
    xSemaphoreGive(adv_mu);
    bool pump_wanted = medtrum_mode  ? med_on && medtrum_conn == BLE_HS_CONN_HANDLE_NONE
                       : tandem_mode ? td_set && tandem_conn == BLE_HS_CONN_HANDLE_NONE
                                     : pod_conn == BLE_HS_CONN_HANDLE_NONE;
    if (adv_watch_due(&pump_watch, pump_wanted, ble_gap_ext_adv_active(POD_INSTANCE), now)) {
        ESP_LOGW(TAG, "advertising: set 0 (%s) was off with nothing connected: on again", set_name(POD_INSTANCE));
        if (medtrum_mode) {
            medtrum_advertise_now();
        } else if (tandem_mode) {
            tandem_advertise_now();
        } else {
            pod_advertise_now();
        }
    }
    /* The Air's own code turns its set off when it has no room for a link. */
    bool cgm_wanted = cgm_on && (air || cgm_conn == BLE_HS_CONN_HANDLE_NONE);
    if (adv_watch_due(&cgm_watch, cgm_wanted, ble_gap_ext_adv_active(CGM_INSTANCE), now)) {
        ESP_LOGW(TAG, "advertising: set 1 (%s) was off with nothing connected: on again", set_name(CGM_INSTANCE));
        cgm_advertise_now();
    }
}

/* One line on the radio's state, for the log (cgm_app, once a minute). */
void ble_diag_line(void)
{
    if (!synced) {
        ESP_LOGI(TAG, "radio: not synced");
        return;
    }
    int host_links = 0;
    for (uint16_t h = 0; h < 32; h++) {
        struct ble_gap_conn_desc d;
        host_links += ble_gap_conn_find(h, &d) == 0;
    }
    ESP_LOGI(TAG, "radio: pump link %s, CGM links %s/%s, host links %d; pump set %s, CGM set %s%s",
             pod_conn != BLE_HS_CONN_HANDLE_NONE || medtrum_conn != BLE_HS_CONN_HANDLE_NONE ||
                     tandem_conn != BLE_HS_CONN_HANDLE_NONE
                 ? "up"
                 : "none",
             cgm_conns[0] != BLE_HS_CONN_HANDLE_NONE ? "up" : "-", cgm_conns[1] != BLE_HS_CONN_HANDLE_NONE ? "up" : "-",
             host_links, ble_gap_ext_adv_active(POD_INSTANCE) ? "on" : "off",
             ble_gap_ext_adv_active(CGM_INSTANCE) ? "on" : "off", cgm_adv_air ? " (Air)" : "");
    /* The least stack each busy task has had left since boot, in bytes: the
     * Air's and the YpsoPump's protocols run in the host task's callbacks. */
    static const char *const names[] = {"nimble_host", "cgm", "ypso", "pod", "tandem", "clock"};
    char line[128];
    size_t at = 0;
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        TaskHandle_t t = xTaskGetHandle(names[i]);
        if (t && at < sizeof line) {
            at += (size_t)snprintf(line + at, sizeof line - at, " %s %u", names[i],
                                   (unsigned)uxTaskGetStackHighWaterMark(t));
        }
    }
    ESP_LOGI(TAG, "stack left at most:%s", at ? line : " (no tasks found)");
}

static void on_sync(void)
{
    static bool listening;
    if (!listening) {
        listening = ble_gap_event_listener_register(&gap_listener, gap_listen, NULL) == 0;
    }
    /* The bond store split (split_read). Here, not at init: the host's
     * privacy setup runs ble_store_config_init again as it starts, which puts
     * the plain store back. */
    ble_hs_cfg.store_read_cb = split_read;
    ble_hs_cfg.store_write_cb = split_write;
    ble_hs_cfg.store_delete_cb = split_delete;
    restore_cgm_irks();
    ble_hs_util_ensure_addr(0);
    ble_hs_id_infer_auto(0, &own_addr_type);
    uint8_t addr[6] = {0};
    ble_hs_id_copy_addr(own_addr_type, addr, NULL);
    ESP_LOGI(TAG, "Bluetooth address %02X:%02X:%02X:%02X:%02X:%02X", addr[5], addr[4], addr[3], addr[2],
             addr[1], addr[0]);
    synced = true;
    if (medtrum_mode) {
        medtrum_advertise_now();
    } else if (tandem_mode) {
        tandem_advertise_now();
    } else {
        pod_advertise_now();
    }
    cgm_advertise_now();
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "Bluetooth host reset: %d", reason);
    synced = false;
}

static void host_task(void *arg)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

/* NimBLE keeps one local IRK, under the board's identity address. When that
 * address changes (a YpsoPump's address, bb01d2b), the old entry no longer
 * matches and fills the only slot: every boot made a new IRK it could not
 * save ("write_local_irk rc=27", "Failed to persist local IRK"). Drop a
 * stale entry before the host starts, so the new one is kept. */
static void drop_stale_local_irk(void)
{
    uint8_t mac[6];
    if (esp_read_mac(mac, ESP_MAC_BT) != ESP_OK) {
        return;
    }
    nvs_handle_t h;
    if (nvs_open("nimble_bond", NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    struct ble_store_value_local_irk v;
    size_t len = sizeof v;
    if (nvs_get_blob(h, "local_irk_1", &v, &len) == ESP_OK && len == sizeof v) {
        bool same = true;
        for (int i = 0; i < 6; i++) {
            same = same && v.addr.val[i] == mac[5 - i]; /* NimBLE keeps addresses little-endian */
        }
        if (!same) {
            nvs_erase_key(h, "local_irk_1");
            nvs_commit(h);
            ESP_LOGI(TAG, "the stored local IRK was for another Bluetooth address: dropped");
        }
    }
    nvs_close(h);
}

void ble_start(uint8_t pump_mode, uint8_t fw, const char *ypso_name)
{
    drop_stale_local_irk();
    events = xQueueCreate(64, sizeof(dash_ev_t));
    medtrum_events = xQueueCreate(16, sizeof(medtrum_ev_t));
    adv_mu = xSemaphoreCreateMutex();
    ypso_mode = pump_mode == PUMP_YPSO;
    medtrum_mode = pump_mode == PUMP_MEDTRUM;
    tandem_mode = pump_mode == PUMP_TANDEM;
    ypso_fw_id = fw;
    if (ypso_name) {
        strncpy(tandem_mode ? tandem_adv_name : ypso_adv_name, ypso_name, sizeof ypso_adv_name - 1);
    }
    if (tandem_mode) {
        tandem_events = xQueueCreate(16, sizeof(tandem_ev_t));
    }
    ESP_ERROR_CHECK(nimble_port_init());
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    /* Bonding, keys kept in flash: LE legacy pairing. The YpsoPump's link
     * pairs by passkey, the CGM's Just Works (security_for); the pod never
     * asks to pair. */
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_bonding = 1;
    security_for(true);
    ble_hs_cfg.sm_sc = 0;
    /* Not NimBLE's GAP service: ours answers the name per connection. Only
     * the chosen pump's services: the pod's, or the YpsoPump's. */
    ble_svc_gatt_init();
    const struct ble_gatt_svc_def *pump = pod_services;
    if (ypso_mode) {
        ypso_build();
        pump = yg->svcs;
    } else if (medtrum_mode) {
        pump = medtrum_services;
    } else if (tandem_mode) {
        tandem_build();
        pump = tandem_svcs;
    }
    const struct ble_gatt_svc_def *all[] = {gap_services, pump, cgm_services, air_services};
    for (size_t i = 0; i < sizeof all / sizeof all[0]; i++) {
        ESP_ERROR_CHECK(ble_gatts_count_cfg(all[i]));
        ESP_ERROR_CHECK(ble_gatts_add_svcs(all[i]));
    }
    ble_store_config_init();
    nimble_port_freertos_init(host_task);
}

int32_t ble_passkey(void)
{
    return passkey_shown;
}

/* The pump's bonds only: the CGM's are kept (the panel's YpsoPump card). */
void ble_forget_bonds(void)
{
    uint8_t list[7 * YPSO_MAX_PEERS];
    size_t n = store_load_ypso_peers(list, sizeof list) / 7;
    store_ns_force = 0;
    for (size_t i = 0; i < n; i++) {
        ble_addr_t a = {.type = list[7 * i]};
        memcpy(a.val, list + 7 * i + 1, 6);
        ble_store_util_delete_peer(&a);
    }
    store_ns_force = -1;
    store_save_ypso_peers(NULL, 0);
}

/* Every bond in one half of the store: the CGM's (cgm) or the pump's. The
 * other half is kept. For a swapped device; logs one line, returns how many. */
size_t ble_forget_half(bool cgm, const char *old_device)
{
    bond_addr_t all[2 * MYNEWT_VAL(BLE_STORE_MAX_BONDS)], pick[2 * MYNEWT_VAL(BLE_STORE_MAX_BONDS)];
    size_t n = 0;
    const int types[] = {BLE_STORE_OBJ_TYPE_OUR_SEC, BLE_STORE_OBJ_TYPE_PEER_SEC};
    for (int t = 0; t < 2; t++) {
        for (int idx = 0; n < sizeof all / sizeof all[0]; idx++) {
            union ble_store_key k = {0};
            k.sec.peer_addr = *BLE_ADDR_ANY;
            k.sec.idx = idx;
            union ble_store_value v;
            /* The plain store, not split_read: the CGM's mark must show. */
            if (ble_store_config_read(types[t], &k, &v) != 0) {
                break;
            }
            all[n].type = v.sec.peer_addr.type;
            memcpy(all[n].val, v.sec.peer_addr.val, 6);
            n++;
        }
    }
    size_t m = bond_half_pick(all, n, cgm, pick, sizeof pick / sizeof pick[0]);
    store_ns_force = cgm ? 1 : 0;
    for (size_t i = 0; i < m; i++) {
        ble_addr_t a = {.type = pick[i].type};
        memcpy(a.val, pick[i].val, 6);
        ble_store_util_delete_peer(&a);
    }
    store_ns_force = -1;
    if (!cgm) {
        store_save_ypso_peers(NULL, 0);
    }
    ESP_LOGW(TAG, "bonds forgotten for the old %s: %u", old_device, (unsigned)m);
    return m;
}

bool ble_connected(void)
{
    return pod_conn != BLE_HS_CONN_HANDLE_NONE;
}

static void notify(uint16_t c, uint16_t handle, const uint8_t *p, size_t n)
{
    if (c == BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    /* With a dozen fragments queued, NimBLE can run short of buffers for a
     * moment: wait for them rather than lose a fragment. */
    for (int tries = 0; tries < 100; tries++) {
        struct os_mbuf *om = ble_hs_mbuf_from_flat(p, (uint16_t)n);
        if (om) {
            int rc = ble_gatts_notify_custom(c, handle, om);
            if (rc == 0) {
                return;
            }
            if (rc != BLE_HS_ENOMEM) {
                ESP_LOGW(TAG, "notification failed: %d", rc);
                return;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    ESP_LOGW(TAG, "notification dropped: no buffers");
}

/* ---- the pod: the radio half of dash_io_t ------------------------------------- */

bool ble_next_event(void *ctx, dash_ev_t *ev, uint32_t timeout_ms)
{
    TickType_t t = timeout_ms == DASH_WAIT_FOREVER ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    if (t == 0 && timeout_ms > 0) {
        t = 1;
    }
    return xQueueReceive(events, ev, t) == pdTRUE;
}

void ble_notify_cmd(void *ctx, const uint8_t *p, size_t n)
{
    notify(pod_conn, cmd_handle, p, n);
}

void ble_notify_data(void *ctx, const uint8_t *p, size_t n)
{
    notify(pod_conn, adv_type == DASH_POD_O5 ? o5_data_handle : data_handle, p, n);
}

void ble_disconnect(void *ctx)
{
    uint16_t c = pod_conn;
    if (c != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(c, BLE_ERR_REM_USER_CONN_TERM);
    }
}

void ble_advertise(void *ctx, const dash_adv_t *adv)
{
    xSemaphoreTake(adv_mu, portMAX_DELAY);
    adv_type = (dash_pod_type_t)adv->pod_type;
    adv_has_id = adv->id != NULL;
    if (adv->id) {
        memcpy(adv_id, adv->id, 4);
    }
    adv_has_pdm_id = adv->pdm_id != NULL;
    if (adv->pdm_id) {
        memcpy(adv_pdm_id, adv->pdm_id, 4);
    }
    adv_fault = adv->fault;
    adv_alerts = adv->alerts;
    bool paired = adv_type == DASH_POD_O5 ? adv_has_pdm_id : adv_has_id;
    xSemaphoreGive(adv_mu);
    ESP_LOGI(TAG, "advertising as %s %s pod (fault 0x%02x, alerts 0x%02x)", paired ? "a paired" : "an unpaired",
             adv_type == DASH_POD_O5 ? "Omnipod 5" : "DASH", adv->fault, adv->alerts);
    pod_advertise_now(); /* while a phone is connected, it takes effect when it leaves */
}

/* ---- the CGM: the radio half of cgm_io_t ---------------------------------------- */

void ble_cgm_send(void *ctx, cgm_chr_t chr, const uint8_t *p, size_t n)
{
    notify(cgm_conn, dex_handle[chr], p, n);
}

void ble_cgm_disconnect(void *ctx)
{
    uint16_t c = cgm_conn;
    if (c != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(c, BLE_ERR_REM_USER_CONN_TERM);
    }
}

void ble_cgm_advertise(void *ctx, bool on, const char *name, const uint8_t addr[6])
{
    xSemaphoreTake(adv_mu, portMAX_DELAY);
    cgm_adv_on = on;
    cgm_adv_air = false;
    strncpy(cgm_adv_name, name, sizeof cgm_adv_name - 1);
    memcpy(cgm_adv_addr, addr, 6);
    xSemaphoreGive(adv_mu);
    cgm_advertise_now();
}

/* ---- the CareSens Air: the radio half of air_io_t ---------------------------------- */

void ble_air_send(void *ctx, int slot, air_chr_t chr, const uint8_t *p, size_t n)
{
    if (slot >= 0 && slot < AIR_CONNS) {
        notify(cgm_conns[slot], air_handle[chr], p, n);
    }
}

void ble_air_disconnect(void *ctx, int slot)
{
    uint16_t c = slot >= 0 && slot < AIR_CONNS ? cgm_conns[slot] : BLE_HS_CONN_HANDLE_NONE;
    if (c != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(c, BLE_ERR_REM_USER_CONN_TERM);
    }
}

void ble_air_advertise(void *ctx, bool on, const char *name, const uint8_t addr[6])
{
    xSemaphoreTake(adv_mu, portMAX_DELAY);
    cgm_adv_on = on;
    cgm_adv_air = true;
    strncpy(cgm_adv_name, name, sizeof cgm_adv_name - 1);
    memcpy(cgm_adv_addr, addr, 6);
    xSemaphoreGive(adv_mu);
    cgm_advertise_now();
}

bool ble_air_adv_active(void *ctx)
{
    return synced && ble_gap_ext_adv_active(CGM_INSTANCE);
}

/* The radio's keys for one central, in the CGM's half of the store only. */
void ble_air_forget(void *ctx, const air_peer_t *peer)
{
    ble_addr_t a = {.type = peer->type};
    memcpy(a.val, peer->val, 6);
    store_ns_force = 1;
    int rc = ble_store_util_delete_peer(&a);
    store_ns_force = -1;
    ESP_LOGI(TAG, "CareSens Air: keys for ..%02X forgotten (%d)", peer->val[0], rc);
}

/* ---- the Tandem pump: the radio half of tandem_io_t ------------------------------- */

bool ble_tandem_next_event(tandem_ev_t *ev, uint32_t timeout_ticks)
{
    return xQueueReceive(tandem_events, ev, timeout_ticks) == pdTRUE;
}

void ble_tandem_notify(td_chr_t chr, const uint8_t *p, size_t n)
{
    notify(tandem_conn, tandem_handle[chr], p, n);
}

void ble_tandem_disconnect(void)
{
    uint16_t c = tandem_conn;
    if (c != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(c, BLE_ERR_REM_USER_CONN_TERM);
    }
}

void ble_tandem_advertise(td_pairing_state_t state, const char *name)
{
    xSemaphoreTake(adv_mu, portMAX_DELAY);
    tandem_adv_set = true;
    tandem_adv_state = state;
    strncpy(tandem_adv_name, name, sizeof tandem_adv_name - 1);
    xSemaphoreGive(adv_mu);
    tandem_advertise_now();
}

/* ---- the Medtrum base: the radio half of medtrum_io_t --------------------------- */

bool ble_medtrum_next_event(void *ctx, medtrum_ev_t *ev, uint32_t timeout_ms)
{
    TickType_t t = timeout_ms == MEDTRUM_WAIT_FOREVER ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    if (t == 0 && timeout_ms > 0) {
        t = 1;
    }
    return xQueueReceive(medtrum_events, ev, t) == pdTRUE;
}

/* A command response, on the WRITE characteristic. */
void ble_medtrum_notify(void *ctx, const uint8_t *p, size_t n)
{
    notify(medtrum_conn, medtrum_write_handle, p, n);
}

/* A status notification, on the READ characteristic. */
void ble_medtrum_notify_status(void *ctx, const uint8_t *p, size_t n)
{
    if (medtrum_status_notify) {
        notify(medtrum_conn, medtrum_read_handle, p, n);
    }
}

void ble_medtrum_disconnect(void *ctx)
{
    uint16_t c = medtrum_conn;
    if (c != BLE_HS_CONN_HANDLE_NONE) {
        ble_gap_terminate(c, BLE_ERR_REM_USER_CONN_TERM);
    }
}

bool ble_medtrum_connected(void)
{
    return medtrum_conn != BLE_HS_CONN_HANDLE_NONE;
}

void ble_medtrum_advertise(void *ctx, bool on, const uint8_t sn[4])
{
    xSemaphoreTake(adv_mu, portMAX_DELAY);
    medtrum_adv_on = on;
    if (sn) {
        memcpy(medtrum_adv_sn, sn, 4);
    }
    xSemaphoreGive(adv_mu);
    /* medtrum_adv_sn holds the advertisement's order, which is the typed serial
     * reversed (see medtrum_serial.h). Log the serial as the user types it and
     * the panel shows it, so the two agree. */
    ESP_LOGI(TAG, "Medtrum %s, serial %02X%02X%02X%02X", on ? "advertising" : "not advertising",
             medtrum_adv_sn[3], medtrum_adv_sn[2], medtrum_adv_sn[1], medtrum_adv_sn[0]);
    medtrum_advertise_now();
}
