/* The status screen's picture (main/screen.c).
 *   make -C test/host screen      runs it; SHOW=1 prints the frames
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdlib.h>

#include "screen.h"
#include "test.h"

int failures, checks;

static int px(const uint8_t *fb, int x, int y)
{
    return (fb[(y / 8) * SCREEN_W + x] >> (y % 8)) & 1;
}

static void show(const char *what, const uint8_t *fb)
{
    if (!getenv("SHOW")) {
        return;
    }
    printf("%s\n+", what);
    for (int x = 0; x < SCREEN_W; x++) putchar('-');
    printf("+\n");
    for (int y = 0; y < SCREEN_H; y++) {
        putchar('|');
        for (int x = 0; x < SCREEN_W; x++) putchar(px(fb, x, y) ? '#' : ' ');
        printf("|\n");
    }
    putchar('+');
    for (int x = 0; x < SCREEN_W; x++) putchar('-');
    printf("+\n");
}

/* Lit pixels in rows y0..y1 */
static int lit(const uint8_t *fb, int y0, int y1)
{
    int n = 0;
    for (int y = y0; y <= y1; y++)
        for (int x = 0; x < SCREEN_W; x++) n += px(fb, x, y);
    return n;
}

/* The leftmost lit column in rows y0..y1, -1 if none */
static int left(const uint8_t *fb, int y0, int y1)
{
    for (int x = 0; x < SCREEN_W; x++)
        for (int y = y0; y <= y1; y++)
            if (px(fb, x, y)) return x;
    return -1;
}

static int same(const uint8_t *a, const uint8_t *b, int y0, int y1)
{
    for (int y = y0; y <= y1; y++)
        for (int x = 0; x < SCREEN_W; x++)
            if (px(a, x, y) != px(b, x, y)) return 0;
    return 1;
}

int main(void)
{
    uint8_t a[SCREEN_BYTES], b[SCREEN_BYTES];
    screen_info_t info = {.ssid = "LabNet", .ip = "192.168.4.1", .n_sims = 2};
    snprintf(info.sims[0].name, sizeof info.sims[0].name, "DASH");
    info.sims[0].connected = true;
    snprintf(info.sims[0].state, sizeof info.sims[0].state, "120.50U left");
    snprintf(info.sims[1].name, sizeof info.sims[1].name, "G7");
    snprintf(info.sims[1].state, sizeof info.sims[1].state, "142 mg/dL");

    CHECK(screen_text_width("") == 0);
    CHECK(screen_text_width("A") == 5);
    CHECK(screen_text_width("192.168.4.1") == 65); /* fits: 12 characters do */

    /* First turn: the network name and the pump */
    screen_render(a, &info, 0);
    show("0 s: name, pump", a);
    CHECK(lit(a, 0, 7) > 0 && lit(a, 9, 16) > 0 && lit(a, 22, 29) > 0 && lit(a, 31, 37) > 0);
    CHECK(px(a, 0, 19) && !px(a, 1, 19) && px(a, 2, 19)); /* the dotted rule */
    CHECK(lit(a, 8, 8) == 0 && lit(a, 38, 39) == 0);       /* the gaps stay dark */

    /* Second turn: the address and the CGM; line 2 stays */
    screen_render(b, &info, SCREEN_PERIOD_MS);
    show("3 s: address, CGM", b);
    CHECK(!same(a, b, 0, 7));
    CHECK(same(a, b, 9, 16));
    CHECK(!same(a, b, 22, 37));

    /* Third turn: back to the first */
    screen_render(b, &info, 2 * SCREEN_PERIOD_MS);
    CHECK(same(a, b, 0, SCREEN_H - 1));

    /* A long name holds, scrolls, then shows its end */
    snprintf(info.ssid, sizeof info.ssid, "ESP-Sim-Pod-53CD");
    screen_render(a, &info, 0);
    screen_render(b, &info, 400);
    CHECK(same(a, b, 0, 7));
    CHECK(left(a, 0, 7) == 0);
    screen_render(b, &info, 1500);
    show("1.5 s: a long name, scrolling", b);
    CHECK(!same(a, b, 0, 7));
    screen_render(a, &info, 2600);
    screen_render(b, &info, 2999);
    CHECK(same(a, b, 0, 7));
    /* at the end its last character's right edge is the screen's */
    CHECK(lit(b, 0, 7) > 0);
    int right = -1;
    for (int x = 0; x < SCREEN_W; x++)
        for (int y = 0; y < 8; y++)
            if (px(b, x, y)) right = x;
    CHECK(right >= SCREEN_W - 2);

    /* A pairing code replaces the connection while it waits for a phone */
    snprintf(info.ssid, sizeof info.ssid, "LabNet");
    screen_render(a, &info, SCREEN_PERIOD_MS);
    snprintf(info.sims[1].code, sizeof info.sims[1].code, "4F");
    snprintf(info.sims[1].code_label, sizeof info.sims[1].code_label, "tx");
    screen_render(b, &info, SCREEN_PERIOD_MS);
    show("3 s: the G7, with its code", b);
    CHECK(!same(a, b, 22, 29));
    CHECK(same(a, b, 31, 37));
    info.sims[1].connected = true;
    screen_render(b, &info, SCREEN_PERIOD_MS);
    info.sims[1].code[0] = 0;
    screen_render(a, &info, SCREEN_PERIOD_MS);
    CHECK(same(a, b, 22, 29)); /* connected: "G7 conn", code or not */
    info.sims[1].connected = false;

    /* A G6's 6-character code, labelled: "G6 tx 81AB7Q" just fits, no scrolling */
    snprintf(info.sims[1].name, sizeof info.sims[1].name, "G6");
    snprintf(info.sims[1].code, sizeof info.sims[1].code, "81AB7Q");
    snprintf(info.sims[1].code_label, sizeof info.sims[1].code_label, "tx");
    CHECK(screen_text_width("G6 tx 81AB7Q") <= SCREEN_W);
    screen_render(a, &info, SCREEN_PERIOD_MS + 100);
    screen_render(b, &info, 2 * SCREEN_PERIOD_MS - 1);
    show("the G6, with its transmitter ID", b);
    CHECK(same(a, b, 22, 37));

    /* An Air's PIN: "Air pin 123456" is 2 characters too wide, so it scrolls */
    snprintf(info.sims[1].name, sizeof info.sims[1].name, "Air");
    snprintf(info.sims[1].code, sizeof info.sims[1].code, "123456");
    snprintf(info.sims[1].code_label, sizeof info.sims[1].code_label, "pin");
    CHECK(screen_text_width("Air pin 123456") > SCREEN_W);
    screen_render(a, &info, SCREEN_PERIOD_MS + 100);
    screen_render(b, &info, 2 * SCREEN_PERIOD_MS - 1);
    show("the Air, with its PIN, scrolled to the end", b);
    CHECK(left(a, 22, 29) == 0);
    CHECK(!same(a, b, 22, 29));
    CHECK(same(a, b, 31, 37));

    /* One simulator: it stays */
    info.n_sims = 1;
    screen_render(a, &info, 0);
    screen_render(b, &info, SCREEN_PERIOD_MS);
    CHECK(same(a, b, 22, 37));

    /* Nothing yet */
    memset(&info, 0, sizeof info);
    screen_render(a, &info, 0);
    show("starting", a);
    CHECK(lit(a, 0, 16) > 0 && lit(a, 22, 37) == 0);

    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
