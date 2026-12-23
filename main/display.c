/*
 * The board's own screen: an SSD1306 OLED on I2C, as on the ESP32-C3 boards
 * with a 0.42" 72x40 window (CONFIG_ESPSIM_DISPLAY). It shows the network and
 * each running simulator; screen.c draws the picture. With no screen at the
 * address, the board carries on without one.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "app.h"
#include "sdkconfig.h"

#if CONFIG_ESPSIM_DISPLAY

#include <string.h>

#include "driver/i2c_master.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "display";

/* The 72x40 window sits at columns 28-99 of the controller's 128 */
#define COL_OFFSET 28
#define FRAME_MS 100   /* redraws: smooth enough to scroll */
#define STATUS_MS 500  /* how often the simulators are asked for their state */

static i2c_master_dev_handle_t dev;
static uint8_t pump_kind;

static esp_err_t cmds(const uint8_t *c, size_t n)
{
    uint8_t buf[32] = {0x00}; /* control byte: commands follow */
    memcpy(buf + 1, c, n);
    return i2c_master_transmit(dev, buf, n + 1, 100);
}

static esp_err_t panel_init(void)
{
    static const uint8_t init[] = {
        0xAE,       /* off while it is set up */
        0xD5, 0x80, /* clock */
        0xA8, 0x27, /* 40 rows */
        0xD3, 0x00, /* no vertical offset */
        0x40,       /* start line 0 */
        0x8D, 0x14, /* charge pump on */
        0x20, 0x00, /* horizontal addressing: a frame is one write */
        0xA1,       /* columns mirrored and rows scanned bottom up: the right way up */
        0xC8,
        0xDA, 0x12, /* COM pins */
        0x81, 0xCF, /* contrast */
        0xD9, 0xF1, /* pre-charge */
        0xDB, 0x40, /* VCOMH */
        0xAD, 0x30, /* the 0.42" panel's internal current reference */
        0xA4,       /* show the RAM */
        0xA6,       /* not inverted */
        0xAF,       /* on */
    };
    return cmds(init, sizeof init);
}

static esp_err_t send_frame(const uint8_t fb[SCREEN_BYTES])
{
    static const uint8_t window[] = {
        0x21, COL_OFFSET, COL_OFFSET + SCREEN_W - 1, /* columns */
        0x22, 0, SCREEN_H / 8 - 1,                   /* pages */
    };
    esp_err_t err = cmds(window, sizeof window);
    if (err != ESP_OK) {
        return err;
    }
    static uint8_t buf[1 + SCREEN_BYTES];
    buf[0] = 0x40; /* control byte: data follows */
    memcpy(buf + 1, fb, SCREEN_BYTES);
    return i2c_master_transmit(dev, buf, sizeof buf, 100);
}

static void gather(screen_info_t *info)
{
    panel_net_status(info->ssid, info->ip);
    info->n_sims = 0;
    sim_status_t *s = &info->sims[info->n_sims];
    memset(s, 0, sizeof *s);
    if (pump_kind == PUMP_YPSO) {
        ypso_app_display_status(s);
    } else if (pump_kind == PUMP_MEDTRUM) {
        medtrum_app_display_status(s);
    } else if (pump_kind == PUMP_TANDEM) {
        tandem_app_display_status(s);
    } else {
        pod_display_status(s);
    }
    info->n_sims++;
    s = &info->sims[info->n_sims];
    memset(s, 0, sizeof *s);
    if (cgm_app_display_status(s)) {
        info->n_sims++;
    }
}

static void display_task(void *arg)
{
    static screen_info_t info;
    static uint8_t fb[SCREEN_BYTES], shown[SCREEN_BYTES];
    int64_t start = esp_timer_get_time() / 1000, asked = -STATUS_MS;
    bool sent = false;
    for (;;) {
        int64_t now = esp_timer_get_time() / 1000;
        if (now - asked >= STATUS_MS) {
            gather(&info);
            asked = now;
        }
        screen_render(fb, &info, (uint32_t)(now - start));
        if (!sent || memcmp(fb, shown, sizeof fb) != 0) {
            if (send_frame(fb) == ESP_OK) {
                memcpy(shown, fb, sizeof fb);
                sent = true;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(FRAME_MS));
    }
}

void display_start(uint8_t pump)
{
    pump_kind = pump;
    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = -1,
        .sda_io_num = CONFIG_ESPSIM_DISPLAY_SDA,
        .scl_io_num = CONFIG_ESPSIM_DISPLAY_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    i2c_master_bus_handle_t bus;
    if (i2c_new_master_bus(&bus_cfg, &bus) != ESP_OK) {
        ESP_LOGW(TAG, "no I2C bus on GPIO %d/%d: no screen", CONFIG_ESPSIM_DISPLAY_SDA, CONFIG_ESPSIM_DISPLAY_SCL);
        return;
    }
    uint16_t addr = 0;
    for (uint16_t a = 0x3C; a <= 0x3D && !addr; a++) {
        if (i2c_master_probe(bus, a, 50) == ESP_OK) {
            addr = a;
        }
    }
    if (!addr) {
        ESP_LOGI(TAG, "no screen at 0x3C or 0x3D on GPIO %d/%d", CONFIG_ESPSIM_DISPLAY_SDA,
                 CONFIG_ESPSIM_DISPLAY_SCL);
        i2c_del_master_bus(bus);
        return;
    }
    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = 400000,
    };
    if (i2c_master_bus_add_device(bus, &dev_cfg, &dev) != ESP_OK || panel_init() != ESP_OK) {
        ESP_LOGW(TAG, "the screen at 0x%02X did not start", addr);
        return;
    }
    ESP_LOGI(TAG, "screen at 0x%02X", addr);
    xTaskCreatePinnedToCore(display_task, "display", 3072, NULL, 1, NULL, tskNO_AFFINITY);
}

#else

void display_start(uint8_t pump)
{
    (void)pump;
}

#endif
