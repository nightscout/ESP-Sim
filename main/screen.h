/* The status screen's picture: portable C, no ESP-IDF, so the host tests can
 * draw it. display.c sends it to the SSD1306.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* The 0.42" OLED's visible window: 72 x 40, in 5 pages of 8 rows. */
#define SCREEN_W 72
#define SCREEN_H 40
#define SCREEN_BYTES (SCREEN_W * SCREEN_H / 8)

/* How long each network line and each simulator stays up, milliseconds. */
#define SCREEN_PERIOD_MS 3000

/* One running simulator, as the screen shows it. */
typedef struct {
    char name[12];  /* short: "DASH", "O5", "Ypso", "Medtrum", "G6", "G7", "Air" */
    bool connected; /* a phone is connected to it */
    char state[24]; /* a few words: "unpaired", "120.50U left", "142 mg/dL" */
    char code[8];   /* a pairing code to show while it waits for a phone, "" none:
                     * a G6's transmitter ID, a G7's 2 characters after DXCM,
                     * a CareSens Air's 6-digit PIN */
    char code_label[4]; /* what the code is called on the screen: "tx", "pin" */
} sim_status_t;

#define SCREEN_MAX_SIMS 2 /* the pump and the CGM */

typedef struct {
    char ssid[33]; /* the network, "" if none yet */
    char ip[16];   /* its address, "" while joining */
    uint8_t n_sims;
    sim_status_t sims[SCREEN_MAX_SIMS];
} screen_info_t;

/* The frame at ms since the screen started: page-major, as the SSD1306 takes
 * it (byte = 8 rows of one column, the top row in bit 0).
 *   line 1      the network name, alternating with its address
 *   line 2      the simulators running ("DASH+G7")
 *   ----------
 *   lines 3-4   each simulator in turn: its name and connection (or, while it
 *               waits for a phone, its pairing code if it has one: "G6 tx
 *               81AB7Q"), its state
 * Text wider than the screen scrolls across within its turn. */
void screen_render(uint8_t fb[SCREEN_BYTES], const screen_info_t *info, uint32_t ms);

/* Width in pixels of text in the screen's 5x7 font (6 a character). */
int screen_text_width(const char *s);
