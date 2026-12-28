/* Host tests for the simulated CareSens Air (components/cgmsim/src/air.c).
 *
 * The frame layouts are Juggluco's (AirGattCallback.java, air.hpp,
 * java.cpp; GPL-3.0-or-later), mirrored for the sensor side. The app key here
 * is a made-up test key, NOT the vendor's; the AES vector was made with
 * `openssl enc -aes-256-cbc` from it, independently of the code under test.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdbool.h>
#include <stdlib.h>

#include "air.h"
#include "air_adc_table.h"
#include "cgm.h"
#include "mbedtls/aes.h"
#include "test.h"

#define TEST_KEY "TEST-ONLY-not-the-vendor-key-000" /* 32 bytes, synthetic */
#define SERIAL "ZZSIM0012345"

/* ---- a fake radio and clock ------------------------------------------------- */

#define MAX_SENT 400

typedef struct {
    int64_t now;
    struct {
        int conn;
        air_chr_t chr;
        uint8_t p[256];
        size_t n;
    } sent[MAX_SENT];
    int n_sent;
    bool advertising;
    bool wanted; /* what the Air last asked the radio for (the board's cgm_adv_on) */
    char adv_name[16];
    int disconnects[AIR_CONNS];
    int forgets;
    air_peer_t forgot;
    int saves;
} afake_t;

static afake_t af;
static int adv_starts; /* times the sim turned advertising on */

static void a_send(void *ctx, int conn, air_chr_t chr, const uint8_t *p, size_t n)
{
    if (af.n_sent < MAX_SENT && n <= sizeof af.sent[0].p) {
        af.sent[af.n_sent].conn = conn;
        af.sent[af.n_sent].chr = chr;
        memcpy(af.sent[af.n_sent].p, p, n);
        af.sent[af.n_sent].n = n;
        af.n_sent++;
    }
}
static air_t *disc_target;
static void a_disconnect(void *ctx, int conn)
{
    af.disconnects[conn]++;
    if (disc_target) {
        air_on_disconnect(disc_target, conn); /* the radio reports it */
    }
}
static void a_advertise(void *ctx, bool on, const char *name, const uint8_t addr[6])
{
    adv_starts += on;
    af.advertising = on;
    af.wanted = on;
    snprintf(af.adv_name, sizeof af.adv_name, "%s", name);
}
static void a_forget(void *ctx, const air_peer_t *p)
{
    af.forgets++;
    af.forgot = *p;
}
static int64_t a_now(void *ctx) { return af.now; }
static bool a_adv_active(void *ctx) { return af.advertising; } /* the fake radio's set */
static void a_save(void *ctx, const air_state_t *st) { af.saves++; }

static const air_io_t aio = {
    .send = a_send,
    .disconnect = a_disconnect,
    .advertise = a_advertise,
    .forget_bond = a_forget,
    .now = a_now,
    .save = a_save,
    .adv_active = a_adv_active,
};

static void clear(void) { af.n_sent = 0; }
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static const air_peer_t PHONE = {1, {0x11, 0x22, 0x33, 0x44, 0x55, 0xc6}};
static const air_peer_t WATCH = {0, {0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6}};
static const air_peer_t OTHER = {1, {0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xf6}};

/* A fresh simulated Air with the test serial, connected on link 0 from peer,
 * subscribed to everything, MTU 247. */
static air_t A;
static void fresh(void)
{
    memset(&af, 0, sizeof af);
    af.now = 1700000000;
    air_state_t st;
    air_state_fresh(&st, SERIAL, 123456, af.now);
    air_init(&A, &st, &aio, true);
    A.hang_up = false; /* the default is on: test_hang_up tests it; here links are held */
    A.burst = false;   /* the default is on: test_burst tests it; here it always advertises */
    disc_target = &A;
}

/* A central connects: the radio stops that advertising set by itself. */
static bool connect_from(int conn, const air_peer_t *peer)
{
    af.advertising = false;
    return air_on_connect(&A, conn, peer);
}

static void link_up(int conn, const air_peer_t *peer)
{
    CHECK(connect_from(conn, peer));
    air_on_mtu(&A, conn, 247);
    for (int c = 0; c < AIR_CHR_COUNT; c++) {
        air_on_subscribe(&A, conn, (air_chr_t)c, true);
    }
}

/* Pairs with the PIN on link conn and checks the verdict. */
static air_bond_t pair(int conn, const air_peer_t *peer)
{
    link_up(conn, peer);
    if (!air_may_pair(&A, conn)) {
        return AIR_REFUSE_LIMIT; /* refused before the PIN */
    }
    return air_on_encrypted(&A, conn, peer, true, true);
}

static void write(int conn, air_chr_t chr, const char *h)
{
    uint8_t b[64];
    size_t n = hex(h, b);
    CHECK(air_on_write(&A, conn, chr, b, n) == AIR_WRITE_OK);
}

static void add_readings(uint32_t from, uint32_t to, uint16_t g)
{
    for (uint32_t s = from; s <= to; s++) {
        af.now = A.st.activated + (int64_t)(s - 1) * AIR_INTERVAL;
        air_add_reading(&A, s, g);
    }
}

/* ---- the CRC, the key, the sensor info ------------------------------------------ */

static void test_crc(void)
{
    CHECK(air_crc16((const uint8_t *)"123456789", 9) == 0x29b1);
    CHECK(air_crc16(NULL, 0) == 0xffff);
    /* Juggluco's byte-wise form (crcver1), ported as a second oracle. */
    uint8_t buf[300];
    for (int i = 0; i < 300; i++) {
        buf[i] = (uint8_t)(i * 37 + 11);
    }
    uint32_t total = 0xffff;
    for (int i = 0; i < 300; i++) {
        uint32_t i2 = (((total << 8) | (total >> 8)) & 0xffff) ^ buf[i];
        uint32_t i10 = i2 ^ ((i2 & 0xff) >> 4);
        uint32_t i11 = i10 ^ ((i10 << 12) & 0xffff);
        total = i11 ^ (((i11 & 0xff) << 5) & 0xffff);
    }
    CHECK(air_crc16(buf, 300) == (uint16_t)total);
}

static void test_auth_frame(void)
{
    uint8_t f[AIR_AUTH_LEN], want[18];
    CHECK(air_auth_frame((const uint8_t *)TEST_KEY, SERIAL, f));
    hex("c001ebc94cb7a92bf9afc90af6703377d67d", want); /* openssl, see the top */
    CHECK_BYTES(f, sizeof f, want, sizeof want);
    /* Decrypts back to the serial with PKCS#7 padding, under IV last6+last6+last4. */
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    mbedtls_aes_setkey_dec(&aes, (const uint8_t *)TEST_KEY, 256);
    uint8_t iv[16], plain[16];
    memcpy(iv, "0123450123452345", 16);
    mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_DECRYPT, 16, iv, f + 2, plain);
    mbedtls_aes_free(&aes);
    CHECK(memcmp(plain, SERIAL, 12) == 0 && plain[12] == 4 && plain[15] == 4);
    CHECK(!air_auth_frame((const uint8_t *)TEST_KEY, "SHORT", f));
}

static void test_info_blob(void)
{
    air_state_t st;
    air_state_fresh(&st, SERIAL, 1, 0);
    uint8_t b[AIR_INFO_LEN];
    air_info_blob(&st, false, b);
    uint16_t crc = (uint16_t)(b[AIR_INFO_LEN - 2] << 8 | b[AIR_INFO_LEN - 1]);
    CHECK(air_crc16(b, AIR_INFO_LEN - 2) == crc);
    CHECK(memcmp(b + 35, SERIAL, 12) == 0); /* sensor_id */
    CHECK(b[71] == 2);                        /* mCLibraryVersion: the rest is read from 2; the vendor app refuses above 2 */
    /* The vendor app's own defaults for the fields it only stores. */
    CHECK(le16(b + 53) == 7200 && le16(b + 57) == 300 && b[59] == 10 && b[60] == 18 && le16(b + 61) == 1);
    CHECK(le16(b + 55) == AIR_INTERVAL);
    air_info_blob(&st, true, b);
    CHECK(air_crc16(b, AIR_INFO_LEN - 2) != (uint16_t)(b[AIR_INFO_LEN - 2] << 8 | b[AIR_INFO_LEN - 1]));
}

static void test_identity(void)
{
    fresh();
    char name[16];
    air_name(&A.st, name);
    CHECK(strcmp(name, "CSAir 2345") == 0);
    air_state_t st;
    air_state_fresh(&st, NULL, 0, 0);
    CHECK(strncmp(st.serial, "ZZSIM", 5) == 0 && strlen(st.serial) == 12); /* clearly not a real serial */
    CHECK(st.pin >= 100000 && st.pin <= 999999);
    CHECK((st.addr[5] & 0xc0) == 0xc0);
    CHECK(st.device_changes == 1 && st.refuse_previous && !st.same_repair_counts && st.max_conns == 1);
    CHECK(!air_valid_serial("abc") && !air_valid_serial("ZZSIM00123456") && air_valid_serial(SERIAL));
    uint8_t out[32];
    size_t n = air_on_read(&A, 0, AIR_CHR_SERIAL, out, sizeof out);
    CHECK(n == 12 && memcmp(out, SERIAL, 12) == 0);
    n = air_on_read(&A, 0, AIR_CHR_SW, out, sizeof out);
    CHECK(n == 3 && memcmp(out, "1.5", 3) == 0);
    n = air_on_read(&A, 0, AIR_CHR_FW, out, sizeof out);
    out[n] = 0;
    CHECK(strcmp((char *)out, "500.300.1.1") >= 0); /* Juggluco's floor */
    /* Advertising, as a sensor: whenever there is room for a link. */
    air_tick(&A);
    CHECK(af.advertising && strcmp(af.adv_name, "CSAir 2345") == 0);
    CHECK(connect_from(0, &PHONE));
    air_tick(&A);
    CHECK(!af.advertising);
    air_set_signal_loss(&A, true);
    air_tick(&A);
    CHECK(!af.advertising && !A.conn[0].used);
}

/* ---- the bond slot and device changes -------------------------------------------- */

static void test_bond_rules(void)
{
    fresh();
    /* Before the bond: the secure characteristics refuse. */
    link_up(0, &PHONE);
    uint8_t c001[2] = {0xc0, 0x01};
    CHECK(air_on_write(&A, 0, AIR_CHR_CONTROL, c001, 2) == AIR_WRITE_AUTH);
    CHECK(air_on_write(&A, 0, AIR_CHR_RECORDS, c001, 2) == AIR_WRITE_AUTH);
    /* Just Works (no PIN) is refused. */
    CHECK(air_on_encrypted(&A, 0, &PHONE, false, true) == AIR_REFUSE_UNAUTH);
    CHECK(af.disconnects[0] == 1 && !A.st.bonded);
    /* First pairing with the PIN. */
    CHECK(pair(0, &PHONE) == AIR_BOND_FIRST);
    CHECK(A.st.bonded && A.st.changes_used == 0);
    air_on_disconnect(&A, 0);
    /* The holder reconnects with its keys. */
    link_up(0, &PHONE);
    CHECK(air_on_encrypted(&A, 0, &PHONE, true, false) == AIR_BOND_OK);
    air_on_disconnect(&A, 0);
    /* Another central with stale keys (an old sensor's): refused, keys dropped. */
    af.forgets = 0;
    link_up(0, &OTHER);
    CHECK(air_on_encrypted(&A, 0, &OTHER, true, false) == AIR_REFUSE_STALE);
    CHECK(af.forgets == 1 && memcmp(&af.forgot, &OTHER, sizeof OTHER) == 0);
    /* The one device change: the watch takes the slot, the phone's keys go. */
    af.forgets = 0;
    CHECK(pair(0, &WATCH) == AIR_BOND_CHANGE);
    CHECK(A.st.changes_used == 1 && memcmp(&A.st.peer, &WATCH, sizeof WATCH) == 0);
    CHECK(af.forgets == 1 && memcmp(&af.forgot, &PHONE, sizeof PHONE) == 0);
    air_on_disconnect(&A, 0);
    /* Switching back to the phone fails (refused before the PIN, by address). */
    link_up(0, &PHONE);
    CHECK(!air_may_pair(&A, 0));
    air_on_disconnect(&A, 0);
    /* And by identity, if it came from another address. */
    link_up(0, &OTHER);
    A.st.device_changes = 5;
    CHECK(air_may_pair(&A, 0));
    CHECK(air_on_encrypted(&A, 0, &PHONE, true, true) == AIR_REFUSE_PREVIOUS);
    A.st.device_changes = 1;
    /* A third central: the limit. */
    CHECK(pair(0, &OTHER) == AIR_REFUSE_LIMIT);
    air_on_disconnect(&A, 0);
    link_up(0, &OTHER);
    air_may_pair(&A, 0);
    CHECK(air_on_encrypted(&A, 0, &OTHER, true, true) == AIR_REFUSE_LIMIT);
    CHECK(memcmp(&A.st.peer, &WATCH, sizeof WATCH) == 0);
    /* Switching again to the second (the holder) works: it is current. */
    link_up(0, &WATCH);
    CHECK(air_on_encrypted(&A, 0, &WATCH, true, false) == AIR_BOND_OK);
    air_on_disconnect(&A, 0);
    /* The holder pairing again (lost keys): free by default... */
    CHECK(pair(0, &WATCH) == AIR_BOND_SAME);
    air_on_disconnect(&A, 0);
    CHECK(A.st.changes_used == 1);
    /* ...or a change, by the setting. */
    air_set_rules(&A, 2, true, true, 1);
    CHECK(pair(0, &WATCH) == AIR_BOND_CHANGE);
    air_on_disconnect(&A, 0);
    CHECK(A.st.changes_used == 2);
    CHECK(pair(0, &WATCH) == AIR_REFUSE_LIMIT);
    air_on_disconnect(&A, 0);

    /* Without "switching back fails", only the counter decides. */
    fresh();
    air_set_rules(&A, 3, false, false, 1);
    CHECK(pair(0, &PHONE) == AIR_BOND_FIRST);
    air_on_disconnect(&A, 0);
    CHECK(pair(0, &WATCH) == AIR_BOND_CHANGE);
    air_on_disconnect(&A, 0);
    CHECK(pair(0, &PHONE) == AIR_BOND_CHANGE);
    air_on_disconnect(&A, 0);
    CHECK(A.st.changes_used == 2);
    /* Device changes 0: no change at all. */
    fresh();
    air_set_rules(&A, 0, true, false, 1);
    CHECK(pair(0, &PHONE) == AIR_BOND_FIRST);
    air_on_disconnect(&A, 0);
    CHECK(pair(0, &WATCH) == AIR_REFUSE_LIMIT);
    air_on_disconnect(&A, 0);
    /* The panel empties the slot: the next pairing is a first one again. */
    air_forget_bond(&A, true);
    CHECK(!A.st.bonded && A.st.changes_used == 0);
    CHECK(pair(0, &WATCH) == AIR_BOND_FIRST);
}

/* Bench, 2026-12-05: a central's connection failed to establish (0x3E).
 * The controller ended the advertising set, no connect event came, and the
 * sim never advertised again. Now it does, after a short grace. */
static void test_advertising_recovers(void)
{
    fresh();
    air_tick(&A);
    CHECK(af.advertising);
    adv_starts = 0;
    af.advertising = false; /* the set ended for a connection that never came up */
    for (int i = 0; i < 3; i++) {
        af.now++;
        air_tick(&A);
        CHECK(adv_starts == 0); /* a real connect event may still be on its way */
    }
    af.now++;
    air_tick(&A);
    CHECK(adv_starts == 1 && af.advertising);
    /* A connection that does come up is not second-guessed. */
    adv_starts = 0;
    CHECK(connect_from(0, &PHONE));
    for (int i = 0; i < 10; i++) {
        af.now++;
        air_tick(&A);
    }
    CHECK(adv_starts == 0 && !af.advertising);
    /* Nor is signal loss: nothing is wanted on air. */
    air_set_signal_loss(&A, true);
    for (int i = 0; i < 10; i++) {
        af.now++;
        air_tick(&A);
    }
    CHECK(adv_starts == 0);
}

/* Advertising as the sensor does: one 5 s burst a minute at the sensor's own
 * second, none while a link is up, and always when the burst is off. */
static void test_burst(void)
{
    fresh();
    CHECK(A.burst == false);
    air_state_t st;
    air_state_fresh(&st, SERIAL, 123456, af.now);
    air_init(&A, &st, &aio, true);
    A.hang_up = false;
    CHECK(A.burst); /* the default */
    int sec = air_burst_second(&A.st);
    CHECK(sec >= 0 && sec < AIR_BURST_PERIOD);
    CHECK(air_burst_second(&st) == sec); /* fixed per sensor */
    /* The burst's second is the second the records are made at: a record made
     * on its tick is in the store when that minute's burst begins, and its
     * time is the burst's first second (the sensor's clock set, as an app's
     * time sync leaves it). */
    CHECK(sec == (int)(A.st.activated % AIR_BURST_PERIOD));
    A.st.clock_synced = true;
    for (uint32_t seq = 1; seq <= 3; seq++) {
        af.now = A.st.activated + (int64_t)(seq - 1) * 300;
        air_add_reading(&A, seq, 120); /* the glucose model's reading, due now */
        air_tick(&A);
        CHECK(af.advertising);
        CHECK(A.st.n_rec == seq && A.st.rec[seq - 1].t == (uint32_t)af.now);
        af.now--; /* and not a second before it */
        air_tick(&A);
        CHECK(!af.advertising);
    }
    /* Another start, another second: not a property of the address. */
    air_state_t later = A.st;
    later.activated += 17;
    CHECK(air_burst_second(&later) == (sec + 17) % AIR_BURST_PERIOD);
    /* Start just after a burst: two minutes give two bursts of 5 ticks. */
    af.now = 1700000040 - (1700000040 % 60) + sec + AIR_BURST_LEN;
    int on_ticks = 0, starts = 0;
    bool was = false;
    for (int i = 0; i < 2 * AIR_BURST_PERIOD; i++) {
        air_tick(&A);
        if (af.advertising) {
            on_ticks++;
            CHECK(((af.now - sec) % AIR_BURST_PERIOD) < AIR_BURST_LEN);
        }
        starts += af.advertising && !was;
        was = af.advertising;
        af.now++;
    }
    CHECK(on_ticks == 2 * AIR_BURST_LEN);
    CHECK(starts == 2);
    /* A link that comes up in a burst: no advertising until it ends. */
    while (!af.advertising) {
        af.now++;
        air_tick(&A);
    }
    CHECK(connect_from(0, &PHONE));
    /* Bench 2026-12-10: the Air forgot to tell the radio, which still
     * wanted its set and started it again 3 s into the link. */
    CHECK(!af.wanted);
    for (int i = 0; i < 2 * AIR_BURST_PERIOD; i++) {
        af.now++;
        air_tick(&A);
        CHECK(!af.advertising && !af.wanted);
    }
    air_on_disconnect(&A, 0);
    /* Off: always on air while there is room. */
    air_set_burst(&A, false);
    for (int i = 0; i < AIR_BURST_PERIOD; i++) {
        af.now++;
        air_tick(&A);
        CHECK(af.advertising);
    }
    /* The status says so. */
    char out[2048];
    CHECK(air_status_json(&A, out, sizeof out) > 0);
    CHECK(strstr(out, "\"burst\":false") != NULL);
    CHECK(strstr(out, "\"burstSecond\":") != NULL);
}

/* A phone pairs from a private address, with its public address as its
 * identity, and later comes back from another private address. Bench,
 * 2026-12-16: the radio had resolved the new address with the kept IRK, but
 * the rules looked only at the address, so the holder pairing again once the
 * change was used was refused as a stranger, and its keys were already gone. */
static void test_private_holder(void)
{
    static const air_peer_t PUB = {0, {0xe0, 0x4e, 0x01, 0x02, 0x03, 0x04}};
    static const air_peer_t RPA1 = {1, {0xd1, 0x11, 0x22, 0x33, 0x44, 0x55}};
    static const air_peer_t RPA2 = {1, {0xc8, 0x66, 0x77, 0x88, 0x99, 0x4a}};
    fresh();
    air_set_rules(&A, 1, true, false, 1);
    link_up(0, &RPA1);
    CHECK(air_may_pair(&A, 0));
    CHECK(air_on_encrypted(&A, 0, &PUB, true, true) == AIR_BOND_FIRST);
    air_on_disconnect(&A, 0);
    A.st.changes_used = 1; /* the one change is gone (another central took and gave it back) */

    /* Unresolved, the new private address is a stranger: refused. */
    link_up(0, &RPA2);
    CHECK(!air_pair_allowed(&A, 0));
    air_on_disconnect(&A, 0);
    /* Resolved to the holder's identity: pairing again is allowed, and free. */
    link_up(0, &RPA2);
    air_on_identity(&A, 0, &PUB);
    CHECK(air_pair_allowed(&A, 0));
    CHECK(air_may_pair(&A, 0));
    CHECK(air_on_encrypted(&A, 0, &PUB, true, true) == AIR_BOND_SAME);
    CHECK(A.st.changes_used == 1 && memcmp(&A.st.peer, &PUB, sizeof PUB) == 0);
    air_on_disconnect(&A, 0);

    /* When pairing again uses a change and none is left: refused before
     * anything changes (the radio keeps the holder's keys on this answer). */
    air_set_rules(&A, 1, true, true, 1);
    af.forgets = 0;
    link_up(0, &RPA1);
    air_on_identity(&A, 0, &PUB);
    CHECK(!air_pair_allowed(&A, 0));
    CHECK(!air_may_pair(&A, 0));
    CHECK(A.st.bonded && A.st.changes_used == 1 && memcmp(&A.st.peer, &PUB, sizeof PUB) == 0);
    CHECK(af.forgets == 0);
    air_on_disconnect(&A, 0);
    /* With a change left it is allowed, and uses it. */
    air_set_rules(&A, 2, true, true, 1);
    link_up(0, &RPA1);
    air_on_identity(&A, 0, &PUB);
    CHECK(air_may_pair(&A, 0));
    CHECK(air_on_encrypted(&A, 0, &PUB, true, true) == AIR_BOND_CHANGE);
    CHECK(A.st.changes_used == 2);
    air_on_disconnect(&A, 0);
}

static void test_connections(void)
{
    fresh();
    CHECK(connect_from(0, &PHONE));
    CHECK(!connect_from(1, &WATCH)); /* one at a time */
    air_set_rules(&A, 1, true, false, 2);
    air_tick(&A);
    CHECK(af.advertising); /* room for a second */
    CHECK(connect_from(1, &WATCH));
    air_tick(&A);
    CHECK(!af.advertising);
    /* A device change drops the old holder's live link. */
    air_on_disconnect(&A, 0);
    air_on_disconnect(&A, 1);
    CHECK(pair(0, &PHONE) == AIR_BOND_FIRST);
    CHECK(pair(1, &WATCH) == AIR_BOND_CHANGE);
    CHECK(!A.conn[0].used && A.conn[1].used);
}

/* ---- the frames ---------------------------------------------------------------- */

static void bonded(void)
{
    fresh();
    CHECK(pair(0, &PHONE) == AIR_BOND_FIRST);
    clear();
}

static void test_handshake(void)
{
    bonded();
    /* Juggluco's 35 bytes: C0 03 "csair", zeros, [34] = 1 for an unused sensor. */
    uint8_t b[AIR_HANDSHAKE_LEN] = {0xc0, 0x03, 'c', 's', 'a', 'i', 'r'};
    b[34] = 1;
    CHECK(air_on_write(&A, 0, AIR_CHR_HANDSHAKE, b, sizeof b) == AIR_WRITE_OK);
    CHECK(af.n_sent == 1 && af.sent[0].chr == AIR_CHR_HANDSHAKE && af.sent[0].n == AIR_HANDSHAKE_LEN);
    CHECK(memcmp(af.sent[0].p, "\xc0\x03" "csair", 7) == 0 && af.sent[0].p[34] == 0);
    /* The handshake point works before the bond too. */
    fresh();
    link_up(0, &PHONE);
    A.st.handshake_result = 1; /* DEVICE MATCH FAILED, from the panel */
    CHECK(air_on_write(&A, 0, AIR_CHR_HANDSHAKE, b, sizeof b) == AIR_WRITE_OK);
    CHECK(af.n_sent == 1 && af.sent[0].p[34] == 1);
}

static void test_app_info(void)
{
    bonded();
    af.now = A.st.activated + 1000;
    /* No key entered: the check is skipped and the flag says OK. */
    uint8_t f[AIR_AUTH_LEN];
    air_auth_frame((const uint8_t *)TEST_KEY, SERIAL, f);
    CHECK(air_on_write(&A, 0, AIR_CHR_CONTROL, f, sizeof f) == AIR_WRITE_OK);
    CHECK(af.n_sent == 1 && af.sent[0].chr == AIR_CHR_CONTROL && af.sent[0].n == AIR_APPINFO_LEN);
    const uint8_t *r = af.sent[0].p;
    CHECK(r[0] == 0xc0 && r[1] == 0x01);
    CHECK(le32(r + 2) == 1000); /* unsynced: seconds since the start */
    CHECK(r[10] == 30 && le16(r + 11) == 10000);
    CHECK(r[30] == 0 && r[31] == 1);
    CHECK(A.key_check == AIR_KEY_SKIPPED);
    /* The synthetic key: right frame passes... */
    air_set_key(&A, (const uint8_t *)TEST_KEY);
    clear();
    CHECK(air_on_write(&A, 0, AIR_CHR_CONTROL, f, sizeof f) == AIR_WRITE_OK);
    CHECK(af.sent[0].p[31] == 1 && A.key_check == AIR_KEY_PASSED);
    /* ...a wrong one fails, and that link gets no records. */
    f[5] ^= 1;
    clear();
    air_on_write(&A, 0, AIR_CHR_CONTROL, f, sizeof f);
    CHECK(af.sent[0].p[31] == 0 && A.key_check == AIR_KEY_FAILED);
    add_readings(1, 3, 120);
    clear();
    write(0, AIR_CHR_RECORDS, "c40100000000");
    CHECK(af.n_sent == 0);
    /* Software 1.3: the legacy C0 01, no key check. */
    bonded();
    A.st.sw = 13;
    write(0, AIR_CHR_CONTROL, "c001102700000000010000");
    CHECK(A.key_check == AIR_KEY_LEGACY && af.n_sent == 1);
    /* Before software 1.5 the answer stops before the QC and key-check bytes;
     * from 1.5 it is the 41 bytes the vendor app reads. */
    CHECK(af.sent[0].n == AIR_APPINFO_LEN_OLD && AIR_APPINFO_LEN_OLD == 30 && AIR_APPINFO_LEN == 41);
}

static void test_start_and_time(void)
{
    bonded();
    af.now = A.st.activated + 600;
    write(0, AIR_CHR_CONTROL, "c00200000000");
    CHECK(af.n_sent == 1 && af.sent[0].n == 14 && af.sent[0].p[0] == 0xc0 && af.sent[0].p[1] == 0x02);
    float eapp;
    uint32_t v = le32(af.sent[0].p + 2);
    memcpy(&eapp, &v, 4);
    CHECK(eapp > 0.074f && eapp < 0.076f); /* inside the vendor calculation's range */
    CHECK(le32(af.sent[0].p + 10) == 600);
    CHECK(A.st.started);
    /* Time sync: C3 02 + Unix seconds. */
    clear();
    write(0, AIR_CHR_CONTROL, "c302f0e1d2c3");
    CHECK(af.n_sent == 1 && af.sent[0].p[0] == 0xc3 && af.sent[0].p[1] == 0x02);
    CHECK(A.st.clock_synced && air_sensor_time(&A.st, af.now) == 0xc3d2e1f0);
    af.now += 10;
    CHECK(air_sensor_time(&A.st, af.now) == 0xc3d2e1f0 + 10);
}

static void test_guard(void)
{
    bonded();
    air_set_behaviour(&A, 15, 0, false, 0); /* accept neither start nor time sync */
    write(0, AIR_CHR_CONTROL, "c302f0e1d2c3");
    CHECK(!A.st.clock_synced && A.guard_count == 1);
    CHECK(af.n_sent == 1); /* still answered: the driver goes on, the log says it */
    write(0, AIR_CHR_CONTROL, "c00207000000");
    CHECK(!A.st.started && A.st.user_id == 0 && A.guard_count == 2);
    write(0, AIR_CHR_CONTROL, "c601");
    write(0, AIR_CHR_CONTROL, "cd01");
    write(0, AIR_CHR_CONTROL, "cc01");
    write(0, AIR_CHR_RECORDS, "ee01");
    CHECK(A.guard_count == 6);
    CHECK(strstr(A.guard_last, "EE 01") != NULL);
    char js[1400];
    CHECK(air_status_json(&A, js, sizeof js) > 0 && strstr(js, "\"guardCount\":6") != NULL);
    /* The address it advertises from, as a phone shows it (most significant first). */
    char want[40];
    snprintf(want, sizeof want, "\"addr\":\"%02X:%02X:%02X:%02X:%02X:%02X\"", A.st.addr[5], A.st.addr[4],
             A.st.addr[3], A.st.addr[2], A.st.addr[1], A.st.addr[0]);
    CHECK(strstr(js, want) != NULL);
}

static void test_sensor_info(void)
{
    bonded();
    write(0, AIR_CHR_CONTROL, "c201");
    for (int i = 0; i < 10; i++) {
        air_service(&A);
    }
    /* MTU 247: chunks of 72, 157, 205, 205, 87 (C2 01 then C2 02s), then C2 03. */
    CHECK(af.n_sent == 6);
    for (int i = 0; i < 5 && i < af.n_sent; i++) {
        CHECK(af.sent[i].n == 2u + air_info_chunks[i]);
    }
    uint8_t got[AIR_INFO_LEN], want[AIR_INFO_LEN];
    size_t pos = 0;
    for (int i = 0; i < af.n_sent - 1; i++) {
        CHECK(af.sent[i].p[0] == 0xc2 && af.sent[i].p[1] == (i ? 2 : 1));
        memcpy(got + pos, af.sent[i].p + 2, af.sent[i].n - 2);
        pos += af.sent[i].n - 2;
    }
    CHECK(af.sent[af.n_sent - 1].p[0] == 0xc2 && af.sent[af.n_sent - 1].p[1] == 3);
    air_info_blob(&A.st, false, want);
    CHECK_BYTES(got, pos, want, sizeof want);
    CHECK(air_crc16(got, AIR_INFO_LEN - 2) == (uint16_t)(got[724] << 8 | got[725]));
    /* A smaller MTU: smaller chunks, the same blob. The CRC switch spoils it. */
    clear();
    air_on_mtu(&A, 0, 100);
    air_set_switches(&A, false, true, false);
    write(0, AIR_CHR_CONTROL, "c201");
    for (int i = 0; i < 20; i++) {
        air_service(&A);
    }
    pos = 0;
    for (int i = 0; i < af.n_sent - 1; i++) {
        CHECK(af.sent[i].n <= 97);
        memcpy(got + pos, af.sent[i].p + 2, af.sent[i].n - 2);
        pos += af.sent[i].n - 2;
    }
    CHECK(pos == AIR_INFO_LEN && af.n_sent == 11); /* each chunk split at 95 */
    CHECK(air_crc16(got, AIR_INFO_LEN - 2) != (uint16_t)(got[724] << 8 | got[725]));
}

/* ---- records, the 12-hour store, backfill ------------------------------------------- */

static int records_sent(uint32_t *seqs, int cap)
{
    int n = 0;
    for (int i = 0; i < af.n_sent; i++) {
        if (af.sent[i].chr == AIR_CHR_RECORDS && af.sent[i].p[0] == 0xc5 && n < cap) {
            seqs[n++] = le32(af.sent[i].p + 12);
        }
    }
    return n;
}

static void drain(void)
{
    for (int i = 0; i < 100; i++) {
        air_service(&A);
    }
}

static void test_records(void)
{
    bonded();
    add_readings(1, 3, 100);
    add_readings(4, 4, 160);
    CHECK(A.st.n_rec == 4);
    /* C4 01 from 2: two records after it. */
    clear();
    write(0, AIR_CHR_RECORDS, "c40102000000");
    CHECK(af.n_sent == 1 && af.sent[0].n == 4 && af.sent[0].p[0] == 0xc4 && le16(af.sent[0].p + 2) == 2);
    write(0, AIR_CHR_RECORDS, "c501");
    drain();
    uint32_t seqs[200];
    CHECK(records_sent(seqs, 200) == 2 && seqs[0] == 3 && seqs[1] == 4);
    /* The record: Juggluco's AirData layout. */
    const uint8_t *r = af.sent[af.n_sent - 1].p;
    CHECK(af.sent[af.n_sent - 1].n == AIR_RECORD_LEN);
    CHECK(r[0] == 0xc5 && r[1] == 0x01 && r[2] == 0);
    CHECK(le32(r + 12) == 4);
    CHECK(le32(r + 16) == 3 * AIR_INTERVAL); /* unsynced clock: seconds since the start */
    CHECK(le16(r + 22) == 3350);
    /* 30 samples from 100 to 160 mg/dL from the table (+-4 noise). */
    int first = le16(r + 24), last = le16(r + 24 + 58);
    CHECK(abs(first - (int)air_adc_of(4, 1020)) <= 4);
    CHECK(abs(last - (int)air_adc_of(4, 1600)) <= 4);
    for (int i = 1; i < 30; i++) {
        CHECK(le16(r + 24 + 2 * i) + 8 >= le16(r + 22 + 2 * i)); /* rising */
    }
    /* From 0: everything. */
    clear();
    write(0, AIR_CHR_RECORDS, "c40100000000");
    CHECK(le16(af.sent[0].p + 2) == 4);
    write(0, AIR_CHR_RECORDS, "c501");
    drain();
    CHECK(records_sent(seqs, 200) == 4 && seqs[0] == 1 && seqs[3] == 4);
    /* C5 01 without a C4 01 on this link sends nothing. */
    air_on_disconnect(&A, 0);
    link_up(0, &PHONE);
    air_on_encrypted(&A, 0, &PHONE, true, false);
    clear();
    write(0, AIR_CHR_RECORDS, "c501");
    drain();
    CHECK(af.n_sent == 0);
}

static void test_store_and_gaps(void)
{
    bonded();
    /* 12 hours kept: 200 readings leave 57..200. */
    add_readings(1, 200, 110);
    CHECK(A.st.n_rec == AIR_STORE && A.st.rec[0].seq == 57 && A.st.rec[AIR_STORE - 1].seq == 200);
    clear();
    write(0, AIR_CHR_RECORDS, "c40100000000");
    CHECK(le16(af.sent[0].p + 2) == AIR_STORE);
    write(0, AIR_CHR_RECORDS, "c501");
    drain();
    uint32_t seqs[200];
    CHECK(records_sent(seqs, 200) == AIR_STORE && seqs[0] == 57 && seqs[AIR_STORE - 1] == 200);
    /* The gap switch: 201..203 are skipped, their numbers too. */
    air_set_switches(&A, true, false, false);
    add_readings(201, 203, 110);
    air_set_switches(&A, false, false, false);
    add_readings(204, 205, 110);
    clear();
    write(0, AIR_CHR_RECORDS, "c401c8000000"); /* from 200 */
    CHECK(le16(af.sent[0].p + 2) == 2);
    write(0, AIR_CHR_RECORDS, "c501");
    drain();
    CHECK(records_sent(seqs, 200) == 2 && seqs[0] == 204 && seqs[1] == 205);
    /* The board was off for an hour: the sensor kept recording, at the value now. */
    add_readings(218, 218, 140);
    CHECK(A.st.rec[A.st.n_rec - 1].seq == 218 && A.st.rec[A.st.n_rec - 13].seq == 206);
    CHECK(A.st.rec[A.st.n_rec - 1].glucose == 140 && A.st.rec[A.st.n_rec - 2].glucose == 110);
    /* Records keep their own time: synced later, an old record's stays. */
    uint32_t t205 = 0;
    for (int i = 0; i < A.st.n_rec; i++) {
        if (A.st.rec[i].seq == 205) {
            t205 = A.st.rec[i].t;
        }
    }
    CHECK(t205 == 204 * AIR_INTERVAL);
}

static void test_ended_and_reset(void)
{
    bonded();
    add_readings(1, 2, 120);
    air_set_switches(&A, false, false, true);
    write(0, AIR_CHR_CONTROL, "c001");
    CHECK(af.n_sent == 1 && af.sent[0].n == 2 && af.sent[0].p[0] == 0xcc && af.sent[0].p[1] == 0x02);
    clear();
    write(0, AIR_CHR_RECORDS, "c40100000000");
    CHECK(le16(af.sent[0].p + 2) == 0);
    add_readings(3, 3, 120);
    CHECK(A.st.n_rec == 2); /* nothing new */
    /* 15 days end it too. */
    bonded();
    af.now = A.st.activated + AIR_SESSION;
    write(0, AIR_CHR_CONTROL, "c001");
    CHECK(af.sent[0].p[0] == 0xcc);
    /* CD 02: the reset goes out, the bond is forgotten. */
    bonded();
    air_reset(&A);
    CHECK(af.n_sent == 1 && af.sent[0].p[0] == 0xcd && af.sent[0].p[1] == 0x02);
    CHECK(!A.st.bonded && af.forgets == 1 && !A.conn[0].used);
    CHECK(pair(0, &PHONE) == AIR_BOND_FIRST && A.st.changes_used == 0); /* the same phone pairs afresh */
}

/* The board is one radio: its controller takes one link per phone, so the
 * sim hangs up ~300 ms (3 air_service calls) after the records, leaving the
 * phone free for the pump (bench 2026-12-06: a released Air link stayed up
 * until the sim hung up, and the pump connect in that gap was dropped). */
static void svc(int n)
{
    for (int i = 0; i < n; i++) {
        air_service(&A);
    }
}

static void test_hang_up(void)
{
    bonded();
    A.hang_up = true;
    add_readings(1, 3, 120);
    clear();
    write(0, AIR_CHR_RECORDS, "c40101000000");
    write(0, AIR_CHR_RECORDS, "c501");
    svc(1); /* the two records go out */
    uint32_t seqs[4];
    CHECK(records_sent(seqs, 4) == 2 && A.conn[0].used);
    svc(AIR_HANG_UP_TICKS - 1);
    CHECK(A.conn[0].used); /* time for the last notification */
    svc(1);
    CHECK(!A.conn[0].used);

    /* Not while the central is still writing. */
    bonded();
    A.hang_up = true;
    add_readings(1, 2, 120);
    write(0, AIR_CHR_RECORDS, "c40100000000");
    write(0, AIR_CHR_RECORDS, "c501");
    svc(2);
    write(0, AIR_CHR_CONTROL, "c001"); /* it asks for something more */
    svc(AIR_HANG_UP_TICKS - 1);
    CHECK(A.conn[0].used);
    svc(1);
    CHECK(!A.conn[0].used);

    /* Nothing to send: done at the count. */
    bonded();
    A.hang_up = true;
    write(0, AIR_CHR_RECORDS, "c40100000000");
    svc(AIR_HANG_UP_TICKS);
    CHECK(!A.conn[0].used);

    /* Not before the records: the info, the handshake. */
    bonded();
    A.hang_up = true;
    write(0, AIR_CHR_CONTROL, "c201");
    svc(50);
    CHECK(A.conn[0].used);

    /* Off by the setting, and off for a held link that gets records pushed. */
    bonded();
    A.hang_up = false;
    write(0, AIR_CHR_RECORDS, "c40100000000");
    svc(20);
    CHECK(A.conn[0].used);
    air_set_hang_up(&A, true);
    air_set_behaviour(&A, 15, AIR_ACCEPT_START | AIR_ACCEPT_TIME, true, 0);
    svc(20);
    CHECK(A.conn[0].used);

    /* The status says what the radio is really doing, and the setting. */
    char js[1400];
    air_set_behaviour(&A, 15, AIR_ACCEPT_START | AIR_ACCEPT_TIME, false, 0);
    CHECK(air_status_json(&A, js, sizeof js) > 0 && strstr(js, "\"hangUp\":true") && strstr(js, "\"advertising\":"));
}

static void test_push_held(void)
{
    bonded();
    add_readings(1, 1, 120);
    write(0, AIR_CHR_RECORDS, "c40101000000");
    write(0, AIR_CHR_RECORDS, "c501");
    drain();
    clear();
    add_readings(2, 2, 120);
    drain();
    CHECK(af.n_sent == 0); /* default: a held link waits to be asked */
    /* The setting: a held link gets what it has not had, unasked. */
    air_set_behaviour(&A, 15, AIR_ACCEPT_START | AIR_ACCEPT_TIME, true, 0);
    add_readings(3, 3, 120);
    drain();
    uint32_t seqs[4];
    CHECK(records_sent(seqs, 4) == 2 && seqs[0] == 2 && seqs[1] == 3);
    clear();
    add_readings(4, 4, 120);
    drain();
    CHECK(records_sent(seqs, 4) == 1 && seqs[0] == 4);
}

/* ---- replaying a recorded session (a made-up one) ----------------------------------------- */

#define RP_COUNT 200
#define RP_START 1700000000u
static uint8_t rp_file[AIR_REPLAY_HEADER + 434 + RP_COUNT * AIR_REPLAY_RECORD];

static void put_le(uint8_t *p, uint32_t v, int n)
{
    for (int i = 0; i < n; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

/* A made-up recording: info bytes i*3, vref 1.5, eapp 0.1, records 300 s
 * apart from the start + 300, temperature 27.00 + k/100, raw values k*10 + i. */
static size_t make_recording(void)
{
    memset(rp_file, 0, sizeof rp_file);
    memcpy(rp_file, AIR_REPLAY_MAGIC, 8);
    put_le(rp_file + 8, RP_COUNT, 4);
    put_le(rp_file + 12, RP_START, 4);
    float vref = 1.5f, eapp = 0.1f;
    uint32_t v;
    memcpy(&v, &vref, 4);
    put_le(rp_file + 16, v, 4);
    memcpy(&v, &eapp, 4);
    put_le(rp_file + 20, v, 4);
    put_le(rp_file + 24, 434, 2);
    for (int i = 0; i < 434; i++) {
        rp_file[AIR_REPLAY_HEADER + i] = (uint8_t)(i * 3);
    }
    for (uint32_t k = 1; k <= RP_COUNT; k++) {
        uint8_t *r = rp_file + AIR_REPLAY_HEADER + 434 + (k - 1) * AIR_REPLAY_RECORD;
        put_le(r, k, 4);
        put_le(r + 4, RP_START + 300 * k, 4);
        put_le(r + 8, 2700 + k, 2);
        for (int i = 0; i < 30; i++) {
            put_le(r + 10 + 2 * i, k * 10 + (uint32_t)i, 2);
        }
    }
    return sizeof rp_file;
}

static void test_replay_loader(void)
{
    air_replay_t r;
    size_t n = make_recording();
    CHECK(air_replay_open(&r, rp_file, n));
    CHECK(r.count == RP_COUNT && r.start == RP_START && r.info_len == 434);
    CHECK(r.vref == 1.5f && r.eapp == 0.1f && r.info[1] == 3);
    air_replay_rec_t rec;
    CHECK(air_replay_record(&r, 1, &rec) && rec.seq == 1 && rec.t == RP_START + 300 && rec.temp_c100 == 2701);
    CHECK(air_replay_record(&r, RP_COUNT, &rec) && rec.adc[29] == RP_COUNT * 10 + 29);
    CHECK(!air_replay_record(&r, 0, &rec) && !air_replay_record(&r, RP_COUNT + 1, &rec));
    /* Not a recording, or sizes that do not add up. */
    CHECK(!air_replay_open(&r, rp_file, n - 1));
    CHECK(!air_replay_open(&r, rp_file, 10));
    CHECK(!air_replay_open(&r, NULL, 0));
    rp_file[0] = 'X';
    CHECK(!air_replay_open(&r, rp_file, n));
    rp_file[0] = 'A';
    put_le(rp_file + 24, 800, 2); /* more info than the C2 body holds */
    CHECK(!air_replay_open(&r, rp_file, n));
    /* A version 1 recording has no expected values. */
    n = make_recording();
    CHECK(air_replay_open(&r, rp_file, n) && r.expected == NULL);
    air_replay_exp_t e;
    CHECK(!air_replay_expected(&r, 1, &e));
    /* Version 2: the same, then 6 bytes per record of what an app should show. */
    static uint8_t v2[sizeof rp_file + RP_COUNT * AIR_REPLAY_EXPECTED];
    memcpy(v2, rp_file, n);
    memcpy(v2, AIR_REPLAY_MAGIC2, 8);
    for (uint32_t k = 1; k <= RP_COUNT; k++) {
        uint8_t *x = v2 + n + (k - 1) * AIR_REPLAY_EXPECTED;
        x[0] = k == 2 ? AIR_EXP_ABOVE : AIR_EXP_NUMBER;
        put_le(x + 1, 100 + k, 2);
        x[3] = (uint8_t)(int8_t)-2;
        x[4] = k == 1 ? AIR_CAL_WARM_UP : AIR_CAL_ALLOWED;
        x[5] = 0;
    }
    size_t n2 = n + RP_COUNT * AIR_REPLAY_EXPECTED;
    CHECK(air_replay_open(&r, v2, n2) && r.expected != NULL && r.count == RP_COUNT);
    CHECK(air_replay_record(&r, RP_COUNT, &rec) && rec.adc[29] == RP_COUNT * 10 + 29);
    CHECK(air_replay_expected(&r, 1, &e) && e.kind == AIR_EXP_NUMBER && e.value == 101 && e.trend == -2 &&
          e.cal == AIR_CAL_WARM_UP);
    CHECK(air_replay_expected(&r, 2, &e) && e.kind == AIR_EXP_ABOVE && e.cal == AIR_CAL_ALLOWED);
    CHECK(!air_replay_expected(&r, 0, &e) && !air_replay_expected(&r, RP_COUNT + 1, &e));
    /* A panel shows the recording's value for the newest record, not the
     * glucose model's (120 here); nothing of the kind when not replaying. */
    char shown[24];
    static air_replay_t rs;
    fresh();
    CHECK(!air_shown_now(&A, shown, sizeof shown));
    CHECK(air_replay_open(&rs, v2, n2));
    air_set_replay_data(&A, &rs);
    CHECK(air_start_replay(&A, 2));
    CHECK(air_shown_now(&A, shown, sizeof shown) && strcmp(shown, "no record yet") == 0);
    air_add_reading(&A, 2, 120);
    CHECK(air_shown_now(&A, shown, sizeof shown) && strcmp(shown, "101 mg/dL") == 0);
    air_add_reading(&A, 3, 120);
    CHECK(air_shown_now(&A, shown, sizeof shown) && strcmp(shown, "above range") == 0);
    CHECK(!air_replay_open(&r, v2, n2 - 1)); /* the expected block cut short */
    CHECK(!air_replay_open(&r, v2, n));      /* a version 2 header with no expected block */
    CHECK(strcmp(air_cal_name(AIR_CAL_NOT_STEADY), "not now: not steady") == 0);
}

static void test_replay(void)
{
    static air_replay_t r;
    CHECK(air_replay_open(&r, rp_file, make_recording()));
    bonded();
    CHECK(!air_start_replay(&A, 10)); /* no recording in this firmware */
    air_set_replay_data(&A, &r);
    int64_t now = af.now;
    CHECK(air_start_replay(&A, 10));
    CHECK(air_replaying(&A) && A.st.activated == now - 10 * AIR_INTERVAL && A.st.clock_synced);
    /* The glucose model's reading 11 is due now: records 1-10 are there. */
    air_add_reading(&A, 1, 120); /* reading 1: no record yet */
    CHECK(A.st.n_rec == 0);
    air_add_reading(&A, 11, 120);
    CHECK(A.st.n_rec == 10 && A.st.rec[0].seq == 1 && A.st.rec[9].seq == 10);
    /* What a panel shows for a replaying Air: never the glucose model's 120.
     * This version 1 recording does not say what an app should show. */
    char shown[24];
    CHECK(air_shown_now(&A, shown, sizeof shown) && strcmp(shown, "not in the recording") == 0);
    CHECK(A.st.rec[0].t == (uint32_t)(A.st.activated + 300) && A.st.rec[9].t == (uint32_t)(A.st.activated + 3000));
    /* The sensor info: the recording's 434 bytes first, so the 72/157/205
     * copy rebuilds them; then a good CRC. */
    clear();
    write(0, AIR_CHR_CONTROL, "c201");
    drain();
    uint8_t core[434];
    size_t at = 0;
    for (int i = 0; i < 3; i++) {
        memcpy(core + at, af.sent[i].p + 2, air_info_chunks[i]);
        at += air_info_chunks[i];
    }
    CHECK(memcmp(core, r.info, 434) == 0);
    uint8_t blob[AIR_INFO_LEN];
    air_replay_info_blob(&r, false, blob);
    CHECK(air_crc16(blob, AIR_INFO_LEN - 2) == (uint16_t)(blob[724] << 8 | blob[725]));
    /* C0 02: the recording's eapp and vref, and the age since the start. */
    clear();
    write(0, AIR_CHR_CONTROL, "c00200000000");
    float eapp, vref;
    uint32_t v = le32(af.sent[0].p + 2);
    memcpy(&eapp, &v, 4);
    v = le32(af.sent[0].p + 6);
    memcpy(&vref, &v, 4);
    CHECK(eapp == 0.1f && vref == 1.5f && le32(af.sent[0].p + 10) == 10 * AIR_INTERVAL);
    /* The records: the recording's raw values and temperature. */
    clear();
    write(0, AIR_CHR_RECORDS, "c40100000000");
    CHECK(le16(af.sent[0].p + 2) == 10);
    write(0, AIR_CHR_RECORDS, "c501");
    drain();
    uint32_t seqs[16];
    CHECK(records_sent(seqs, 16) == 10 && seqs[0] == 1);
    const uint8_t *f = af.sent[1].p;
    CHECK(le32(f + 12) == 1 && le32(f + 16) == (uint32_t)(A.st.activated + 300));
    CHECK(le16(f + 22) == 2701 && le16(f + 24) == 10 && le16(f + 24 + 58) == 39);
    /* Past the recording's end: nothing more. */
    add_readings(12, RP_COUNT + 5, 120);
    CHECK(A.st.rec[A.st.n_rec - 1].seq == RP_COUNT);
    /* A new sensor is synthetic again until replay is asked for. */
    air_new_sensor(&A, NULL, 0);
    CHECK(!air_replaying(&A));
}

/* ---- with the glucose model ----------------------------------------------------------- */

static air_t *glue_air;
static void g_reading(void *ctx, const cgm_reading_t *r) { air_add_reading(glue_air, r->seq, r->glucose); }
static void g_send(void *ctx, cgm_chr_t chr, const uint8_t *p, size_t n) {}
static void g_disc(void *ctx) {}
static int g_adv;
static void g_advertise(void *ctx, bool on, const char *name, const uint8_t addr[6]) { g_adv += on; }

/* Package SIM-AIR-ADC: the raw-value table (generated from the phone's calculation, which
 * reads each value back as its target +-1 mg/dL at 40-120). Here: each band rises with glucose,
 * the bands follow the record count, the interpolation lands on the table's whole values, and
 * glucose outside 40-400 extends the ends. */
static void test_adc_table(void)
{
    for (int b = 0; b < AIR_ADC_BANDS; b++) {
        for (int k = 1; k <= AIR_ADC_TABLE_HI - AIR_ADC_TABLE_LO; k++) {
            CHECK(air_adc_table[b][k] > air_adc_table[b][k - 1]);
        }
    }
    CHECK(air_adc_band(1) == 0 && air_adc_band(AIR_ADC_BAND_FIRST - 1) == 0);
    CHECK(air_adc_band(AIR_ADC_BAND_FIRST) == 1);
    CHECK(air_adc_band(AIR_ADC_BAND_FIRST + AIR_ADC_BAND_STEP) == 2);
    CHECK(air_adc_band(100000) == AIR_ADC_BANDS - 1);
    for (int g = AIR_ADC_TABLE_LO; g <= AIR_ADC_TABLE_HI; g++) {
        CHECK(air_adc_of(500, g * 10) == air_adc_table[air_adc_band(500)][g - AIR_ADC_TABLE_LO]);
    }
    uint16_t mid = air_adc_of(500, 1345), lo = air_adc_of(500, 1340), hi = air_adc_of(500, 1350);
    CHECK(mid >= lo && mid <= hi);
    CHECK(air_adc_of(500, 300) < air_adc_of(500, 400) && air_adc_of(500, 4200) > air_adc_of(500, 4000));
}

static void test_with_cgm(void)
{
    fresh();
    glue_air = &A;
    static const cgm_io_t gio = {
        .send = g_send, .disconnect = g_disc, .advertise = g_advertise, .now = a_now, .on_reading = g_reading,
    };
    static cgm_t c;
    cgm_state_t st;
    cgm_state_fresh(&st, CGM_AIR, "2345", af.now);
    st.glucose = 150;
    cgm_init(&c, &st, &gio);
    char name[16];
    cgm_name(&c.st, name);
    CHECK(strcmp(name, "CSAir 2345") == 0);
    for (int i = 0; i < 3 * AIR_INTERVAL; i++) {
        af.now++;
        cgm_tick(&c);
    }
    CHECK(g_adv == 0); /* the Dexcom radio stays quiet */
    CHECK(A.st.n_rec == 4 && A.st.rec[0].seq == 1 && A.st.rec[0].glucose == 150);
    CHECK(cgm_current_state(&c.st, af.now) == CGM_STATE_OK); /* no warm-up: raw from the start */
}

void test_air_all(void)
{
    test_adc_table();
    int before = checks;
    test_crc();
    test_auth_frame();
    test_info_blob();
    test_identity();
    test_bond_rules();
    test_private_holder();
    test_connections();
    test_advertising_recovers();
    test_burst();
    test_hang_up();
    test_handshake();
    test_app_info();
    test_start_and_time();
    test_guard();
    test_sensor_info();
    test_records();
    test_store_and_gaps();
    test_ended_and_reset();
    test_push_held();
    test_replay_loader();
    test_replay();
    test_with_cgm();
    printf("  CareSens Air: %d checks\n", checks - before);
}
