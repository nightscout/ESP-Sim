/*
 * The simulated Tandem pump behind standard input and output, for programs
 * that are not C to drive it: tools/tandemgen pairs with it using
 * faketandem's own client code and compares its answers with faketandem's.
 *
 * One command a line, each answered by what the pump sent and then "ok":
 *   clock <unix ms>          the board's time (UTC)
 *   tick                     a second's tick
 *   connect <att mtu>        "refused" when the pump takes no connection
 *   subscribe <chr> <0|1>
 *   write <chr> <hex>
 *   disconnect
 *   key <hex>                a session with this key, as after pairing
 *   code <six digits>
 *   pairing <0-3>            the pairing state
 *   seed <n>                 the random numbers' seed
 *   reservoir <milliunits>   what the reservoir holds
 *   battery <percent>
 *   raise <td_note_t> <bit> <fault code>   the pump raises a notification
 *   basalcycle <0|1>         the five-minute basal cycle
 * and the pump's lines:
 *   notify <chr> <hex>
 *   dropped                  the pump ended the connection
 *   log <text>
 * Characteristics are td_chr_t's numbers.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tandem.h"

static tandem_t pump;
static int64_t now_ms = 1767225600000LL; /* 2026-01-01T00:00:00Z */
static uint32_t seed = 1;
static bool dropping;
static bool started;

static int64_t io_now(void *ctx)
{
    return now_ms;
}

static int32_t io_offset(void *ctx)
{
    return 0;
}

static void io_random(void *ctx, uint8_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        seed = seed * 1664525u + 1013904223u;
        out[i] = (uint8_t)(seed >> 24);
    }
}

static void io_notify(void *ctx, td_chr_t chr, const uint8_t *p, size_t n)
{
    printf("notify %d ", (int)chr);
    for (size_t i = 0; i < n; i++) {
        printf("%02x", p[i]);
    }
    putchar('\n');
}

static void io_disconnect(void *ctx)
{
    dropping = true;
}

static void io_log(void *ctx, const char *msg)
{
    printf("log %s\n", msg);
}

static const tandem_io_t io = {
    .now_ms = io_now,
    .utc_offset = io_offset,
    .random = io_random,
    .notify = io_notify,
    .disconnect = io_disconnect,
    .log = io_log,
};

static size_t unhex(const char *h, uint8_t *out, size_t cap)
{
    size_t n = 0;
    unsigned v;
    while (n < cap && sscanf(h, "%2x", &v) == 1) {
        out[n++] = (uint8_t)v;
        h += 2;
    }
    return n;
}

int main(void)
{
    static tandem_state_t st;
    tandem_state_default(&st);
    tandem_init(&pump, &st, &io);

    char line[2048];
    while (fgets(line, sizeof line, stdin)) {
        char arg[1600] = "";
        int a = 0, b = 0;
        long long t = 0;
        uint8_t bytes[600];
        if (sscanf(line, "clock %lld", &t) == 1) {
            /* The pump has not run yet: it starts at the first clock. */
            bool first = !started;
            started = true;
            now_ms = t;
            if (first) {
                tandem_init(&pump, &st, &io);
            }
        } else if (strncmp(line, "tick", 4) == 0) {
            tandem_tick(&pump);
        } else if (sscanf(line, "connect %d", &a) == 1) {
            if (!tandem_on_connect(&pump, (uint16_t)a)) {
                puts("refused");
            }
        } else if (sscanf(line, "subscribe %d %d", &a, &b) == 2) {
            tandem_on_subscribe(&pump, (td_chr_t)a, b != 0);
        } else if (sscanf(line, "write %d %1599s", &a, arg) == 2) {
            size_t n = unhex(arg, bytes, sizeof bytes);
            tandem_on_write(&pump, (td_chr_t)a, bytes, n);
        } else if (strncmp(line, "disconnect", 10) == 0) {
            tandem_on_disconnect(&pump);
        } else if (sscanf(line, "key %1599s", arg) == 1) {
            size_t n = unhex(arg, bytes, sizeof bytes);
            tandem_set_authenticated(&pump, bytes, n);
        } else if (sscanf(line, "code %1599s", arg) == 1) {
            if (!tandem_set_pairing_code(&pump, arg)) {
                puts("log not a pairing code");
            }
        } else if (sscanf(line, "pairing %d", &a) == 1) {
            tandem_set_pairing_state(&pump, (td_pairing_state_t)a);
        } else if (sscanf(line, "seed %d", &a) == 1) {
            seed = (uint32_t)a;
        } else if (sscanf(line, "reservoir %lld", &t) == 1) {
            tandem_set_reservoir(&pump, (double)t / 1000);
        } else if (sscanf(line, "battery %d", &a) == 1) {
            tandem_set_battery(&pump, a);
        } else if (sscanf(line, "raise %d %d %lld", &a, &b, &t) == 3) {
            tandem_raise(&pump, (td_note_t)a, (uint8_t)b, (uint32_t)t);
        } else if (sscanf(line, "basalcycle %d", &a) == 1) {
            tandem_set_basal_cycle(&pump, a != 0);
        } else {
            puts("log unknown command");
        }
        if (dropping) {
            dropping = false;
            tandem_on_disconnect(&pump);
            puts("dropped");
        }
        puts("ok");
        fflush(stdout);
    }
    return 0;
}
