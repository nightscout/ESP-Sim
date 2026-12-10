/* Host tests for the simulated G6 transmitter and G7 sensor. Byte vectors
 * marked "upstream" are from CGMBLEKit's and G7SensorKit's own tests. */
#include <stdbool.h>
#include <math.h>
#include <stdlib.h>

#include "cgm.h"
#include "dash.h"
#include "test.h"

/* ---- a fake radio and clock ------------------------------------------------- */

#define MAX_SENT 64

typedef struct {
    int64_t now;
    struct {
        cgm_chr_t chr;
        uint8_t p[32];
        size_t n;
    } sent[MAX_SENT];
    int n_sent;
    bool advertising;
    char adv_name[16];
    int disconnects;
    int saves;
} fake_t;

static fake_t fk;
static const uint8_t AUTH_OK[3] = {0x05, 0x01, 0x01};

static void f_send(void *ctx, cgm_chr_t chr, const uint8_t *p, size_t n)
{
    if (fk.n_sent < MAX_SENT && n <= sizeof fk.sent[0].p) {
        fk.sent[fk.n_sent].chr = chr;
        memcpy(fk.sent[fk.n_sent].p, p, n);
        fk.sent[fk.n_sent].n = n;
        fk.n_sent++;
    }
}
static void f_disconnect(void *ctx) { fk.disconnects++; }
static void f_advertise(void *ctx, bool on, const char *name, const uint8_t addr[6])
{
    fk.advertising = on;
    snprintf(fk.adv_name, sizeof fk.adv_name, "%s", name);
}
static int64_t f_now(void *ctx) { return fk.now; }
static void f_save(void *ctx, const cgm_state_t *st) { fk.saves++; }

static const cgm_io_t fio = {
    .send = f_send,
    .disconnect = f_disconnect,
    .advertise = f_advertise,
    .now = f_now,
    .save = f_save,
};

static void clear_sent(void) { fk.n_sent = 0; }

/* A phone connects: the radio stops advertising by itself. */
static void connect(cgm_t *c)
{
    fk.advertising = false;
    cgm_on_connect(c);
}

/* Runs the clock forward a second at a time. */
static void run(cgm_t *c, int seconds)
{
    for (int i = 0; i < seconds; i++) {
        fk.now++;
        cgm_tick(c);
    }
}

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static bool crc_ok(const uint8_t *p, size_t n) { return n > 2 && cgm_crc16(p, n - 2) == le16(p + n - 2); }

/* ---- message formats against upstream vectors --------------------------------- */

static void test_formats(void)
{
    uint8_t want[32], got[32];
    size_t n;

    /* CRC-CCITT (XModem), and messages from CGMBLEKit's tests. */
    const char *vectors[] = {
        "2500470272007cff710001000000fa1d", "3100680a00008a715700cc0006ffc42a",
        "33002b290090012900ae00800050e929001225", "4b0001000011df2900005100037000f00009b6",
        "2700012bfd71002bfd710096fd71000f6a", "51000100b7ff52006604530032000000e6cb9805",
    };
    for (size_t i = 0; i < sizeof vectors / sizeof vectors[0]; i++) {
        n = hex(vectors[i], want);
        CHECK(crc_ok(want, n));
    }

    /* The G6 login hash (upstream: TransmitterIDTests). */
    n = hex("0123456789abcdef", want);
    cgm_g6_hash("123456", want, got);
    n = hex("e60d4a7999b0fbb2", want);
    CHECK_BYTES(got, 8, want, n);

    cgm_state_t st;
    memset(&st, 0, sizeof st);
    st.kind = CGM_G6;
    st.activated = 1700000000;

    /* G6 time (upstream). */
    st.session_start = st.activated + 0x71ff7c;
    n = cgm_g6_time_msg(&st, st.activated + 0x720247, got);
    CHECK_BYTES(got, n, want, hex("2500470272007cff710001000000fa1d", want));
    /* No session: start 0xffffffff (as upstream's "250096fd7100ffffffff01000000226d"). */
    st.session_start = 0;
    n = cgm_g6_time_msg(&st, st.activated + 0x71fd96, got);
    CHECK_BYTES(got, n, want, hex("250096fd7100ffffffff01000000226d", want));

    /* G6 glucose (upstream). */
    cgm_reading_t r = {.t = (uint32_t)(st.activated + 0x57718a), .seq = 0x0a68, .glucose = 204, .state = 6, .trend = -1};
    n = cgm_g6_glucose_msg(&st, &r, 0x31, got);
    CHECK_BYTES(got, n, want, hex("3100680a00008a715700cc0006ffc42a", want));

    /* G7 glucose: upstream "4e00c35501002601000106008a00060187000f" but for the
     * predicted value and calibration byte, which the simulator leaves out. */
    cgm_state_t s7;
    memset(&s7, 0, sizeof s7);
    s7.kind = CGM_G7;
    s7.activated = 1700000000;
    int64_t now = s7.activated + 0x0155c3;
    cgm_reading_t r7 = {.t = (uint32_t)(now - 6), .seq = 0x0126, .glucose = 138, .state = 6, .trend = 1};
    n = cgm_g7_glucose_msg(&s7, &r7, now, got);
    CHECK(n == 19);
    n = hex("4e00c35501002601000106008a000601", want);
    CHECK_BYTES(got, 16, want, n);
    CHECK(le16(got + 16) == 0xffff);
    /* In warm-up: no glucose, no trend (upstream "4e00cd000000030000010500ffff027fffff01"). */
    now = s7.activated + 0xcd;
    cgm_reading_t w = {.t = (uint32_t)(now - 5), .seq = 3, .glucose = 0, .state = 2, .trend = 0x7f};
    n = cgm_g7_glucose_msg(&s7, &w, now, got);
    CHECK_BYTES(got, 18, want, hex("4e00cd000000030000010500ffff027fffff", want));

    /* G7 backfill record (upstream G7BackfillMessage: "45a100 00 9600 06 0f fc"). */
    cgm_reading_t b = {.t = (uint32_t)(s7.activated + 0x00a145), .glucose = 0x96, .state = 6, .trend = -4};
    n = cgm_g7_backfill_record(&s7, &b, got);
    CHECK(n == 9);
    n = hex("45a10000960006", want);
    CHECK_BYTES(got, 7, want, n);
    CHECK(got[8] == 0xfc);

    /* Names. */
    char name[16];
    memcpy(st.id, "81AB7Q", 7);
    cgm_name(&st, name);
    CHECK(strcmp(name, "Dexcom7Q") == 0);
    memcpy(s7.id, "K3", 3);
    cgm_name(&s7, name);
    CHECK(strcmp(name, "DXCMK3") == 0);
    CHECK(cgm_valid_g6_id("81AB7Q"));
    CHECK(!cgm_valid_g6_id("81AB7"));
    CHECK(!cgm_valid_g6_id("81ab7q"));
}

/* ---- a G7 session, as G7SensorKit drives it ------------------------------------- */

static int find(cgm_chr_t chr, uint8_t op, int from)
{
    for (int i = from; i < fk.n_sent; i++) {
        if (fk.sent[i].chr == chr && fk.sent[i].p[0] == op) {
            return i;
        }
    }
    return -1;
}

static void test_g7(void)
{
    static cgm_t c;
    cgm_state_t st;
    memset(&fk, 0, sizeof fk);
    fk.now = 1800000000;
    cgm_state_fresh(&st, CGM_G7, NULL, fk.now);
    CHECK(st.kind == CGM_G7 && strlen(st.id) == 2);
    CHECK((st.addr[5] & 0xc0) == 0xc0);
    cgm_init(&c, &st, &fio);

    /* A reading at once, in warm-up, and an advertising window. */
    cgm_tick(&c);
    CHECK(c.st.n_hist == 1 && c.st.hist[0].state == CGM_STATE_WARMUP);
    CHECK(fk.advertising && strncmp(fk.adv_name, "DXCM", 4) == 0);
    run(&c, 61);
    CHECK(!fk.advertising); /* the window closed: reading 1 missed */

    /* Skip the warm-up: the next reading is OK, and due now. */
    cgm_set_glucose(&c, 150, 10);
    cgm_skip_warmup(&c);
    CHECK(cgm_current_state(&c.st, fk.now) == CGM_STATE_OK);
    run(&c, 1);
    const cgm_reading_t *r = &c.st.hist[c.st.n_hist - 1];
    CHECK(r->state == CGM_STATE_OK && r->glucose == 150 && r->trend == 10);
    CHECK(c.st.glucose == 150); /* the wave's centre stays */
    CHECK(fk.advertising);

    /* The phone connects and listens to auth: it is told the session is
     * authenticated and bonded, subscribes to control, and gets the reading. */
    connect(&c);
    CHECK(!c.advertising);
    clear_sent();
    cgm_on_subscribe(&c, CGM_CHR_AUTH, true);
    CHECK(fk.n_sent == 1 && fk.sent[0].chr == CGM_CHR_AUTH);
    CHECK_BYTES(fk.sent[0].p, fk.sent[0].n, AUTH_OK, 3);
    cgm_on_subscribe(&c, CGM_CHR_CONTROL, true);
    int g = find(CGM_CHR_CONTROL, 0x4e, 0);
    CHECK(g >= 0 && fk.sent[g].n == 19);
    if (g >= 0) {
        const uint8_t *m = fk.sent[g].p;
        uint32_t ts = le32(m + 2), age = le16(m + 10);
        CHECK(le16(m + 12) == 150 && m[14] == 6);
        CHECK(fk.now - ts == c.st.activated);      /* the app's activation date */
        CHECK(fk.now - age == r->t);               /* the reading's time */
        CHECK(le16(m + 6) == r->seq);
    }
    /* Backfill: the warm-up reading the phone missed, then 0x59. */
    clear_sent();
    cgm_on_subscribe(&c, CGM_CHR_BACKFILL, true);
    CHECK(fk.n_sent == 2);
    CHECK(fk.sent[0].chr == CGM_CHR_BACKFILL && fk.sent[0].n == 9 && fk.sent[0].p[6] == CGM_STATE_WARMUP);
    CHECK(fk.sent[1].chr == CGM_CHR_CONTROL && fk.sent[1].p[0] == 0x59);
    /* Extended version. */
    clear_sent();
    cgm_on_write(&c, CGM_CHR_CONTROL, (const uint8_t *)"\x52", 1);
    CHECK(fk.n_sent == 1 && fk.sent[0].n == 15 && fk.sent[0].p[0] == 0x52);
    CHECK(le32(fk.sent[0].p + 2) == 907200 && le16(fk.sent[0].p + 6) == 27 * 60);
    /* Quiet for 3 seconds: the sensor hangs up. */
    run(&c, 3);
    CHECK(fk.disconnects == 1);
    cgm_on_disconnect(&c);
    run(&c, 5);
    CHECK(!fk.advertising); /* delivered: no more advertising until the next reading */

    /* Signal loss: three readings are missed, then backfilled. */
    cgm_set_signal_loss(&c, true);
    run(&c, 3 * CGM_READING_INTERVAL);
    CHECK(!fk.advertising);
    cgm_set_signal_loss(&c, false);
    for (int i = 0; i < CGM_READING_INTERVAL && !fk.advertising; i++) {
        run(&c, 1); /* until the next reading's window opens */
    }
    CHECK(fk.advertising);
    connect(&c);
    clear_sent();
    cgm_on_subscribe(&c, CGM_CHR_AUTH, true);
    cgm_on_subscribe(&c, CGM_CHR_CONTROL, true);
    cgm_on_subscribe(&c, CGM_CHR_BACKFILL, true);
    int recs = 0;
    for (int i = 0; i < fk.n_sent; i++) {
        recs += fk.sent[i].chr == CGM_CHR_BACKFILL;
    }
    CHECK(recs == 3);
    CHECK(find(CGM_CHR_CONTROL, 0x59, 0) > find(CGM_CHR_CONTROL, 0x4e, 0));
    cgm_on_disconnect(&c);

    /* After 10.5 days, the session has ended: no glucose. */
    fk.now = c.st.activated + 10 * 86400 + 12 * 3600 + 1;
    cgm_tick(&c);
    r = &c.st.hist[c.st.n_hist - 1];
    CHECK(r->state == CGM_STATE_G7_SESSION_ENDED && r->glucose == 0);
}

/* ---- a G6 session in passive mode (CGMBLEKit's default) --------------------------- */

static void test_g6_passive(void)
{
    static cgm_t c;
    cgm_state_t st;
    memset(&fk, 0, sizeof fk);
    fk.now = 1800000000;
    cgm_state_fresh(&st, CGM_G6, "81AB7Q", fk.now);
    CHECK(strcmp(st.id, "81AB7Q") == 0);
    cgm_init(&c, &st, &fio);
    cgm_skip_warmup(&c);
    cgm_set_glucose(&c, 100, -20);
    cgm_set_signal_loss(&c, true);
    run(&c, 2 * CGM_READING_INTERVAL);
    cgm_set_signal_loss(&c, false);
    run(&c, CGM_READING_INTERVAL);
    CHECK(fk.advertising && strcmp(fk.adv_name, "Dexcom7Q") == 0);

    connect(&c);
    clear_sent();
    cgm_on_subscribe(&c, CGM_CHR_AUTH, true);
    cgm_on_subscribe(&c, CGM_CHR_CONTROL, true);
    /* Time, then glucose (0x4f), both with good CRCs. */
    int t = find(CGM_CHR_CONTROL, 0x25, 0), g = find(CGM_CHR_CONTROL, 0x4f, 0);
    CHECK(t >= 0 && g > t);
    if (t < 0 || g < 0) {
        return;
    }
    CHECK(fk.sent[t].n == 16 && crc_ok(fk.sent[t].p, 16));
    CHECK(fk.sent[g].n == 16 && crc_ok(fk.sent[g].p, 16));
    uint32_t cur = le32(fk.sent[t].p + 2), start = le32(fk.sent[t].p + 6);
    CHECK(fk.now - cur == c.st.activated);
    CHECK(start <= cur && cur - start >= 2 * 3600); /* warm-up over */
    const cgm_reading_t *r = &c.st.hist[c.st.n_hist - 1];
    CHECK(le32(fk.sent[g].p + 6) == r->t - c.st.activated);
    CHECK(le16(fk.sent[g].p + 10) == r->glucose && fk.sent[g].p[12] == 6);
    CHECK((int8_t)fk.sent[g].p[13] == r->trend && r->trend >= -20 && r->trend <= 20); /* -20 times the wave's cosine */

    /* Backfill: frames, then 0x51 whose length, CRC and times match them, as
     * CGMBLEKit checks. */
    clear_sent();
    cgm_on_subscribe(&c, CGM_CHR_BACKFILL, true);
    uint8_t buf[512];
    size_t total = 0;
    int frames = 0;
    for (int i = 0; i < fk.n_sent; i++) {
        if (fk.sent[i].chr == CGM_CHR_BACKFILL) {
            CHECK(fk.sent[i].p[0] == frames + 1); /* numbered from 1 */
            memcpy(buf + total, fk.sent[i].p, fk.sent[i].n);
            total += fk.sent[i].n;
            frames++;
        }
    }
    int m = find(CGM_CHR_CONTROL, 0x51, 0);
    CHECK(frames >= 1 && m >= 0);
    if (m < 0) {
        return;
    }
    const uint8_t *bm = fk.sent[m].p;
    CHECK(fk.sent[m].n == 20 && crc_ok(bm, 20));
    CHECK(le32(bm + 12) == total);
    CHECK(le16(bm + 16) == cgm_crc16(buf, total));
    /* The records: the frames' payloads, after a 4-byte header. */
    uint8_t data[512];
    size_t dn = 0;
    for (size_t off = 0; off < total;) {
        size_t fl = (total - off) >= 20 ? 20 : total - off;
        memcpy(data + dn, buf + off + 2, fl - 2);
        dn += fl - 2;
        off += fl;
    }
    size_t nrec = (dn - 4) / 8;
    CHECK(nrec == 3);
    CHECK(le32(data + 4) == le32(bm + 4));
    CHECK(le32(data + 4 + 8 * (nrec - 1)) == le32(bm + 8));
    CHECK(le16(data + 4 + 4) == 100); /* the first missed reading */

    /* Version: 0x4b, 19 bytes, not a 180-day ("Anubis") transmitter. */
    clear_sent();
    uint8_t req[3] = {0x4a};
    uint16_t crc = cgm_crc16(req, 1);
    req[1] = (uint8_t)crc;
    req[2] = (uint8_t)(crc >> 8);
    cgm_on_write(&c, CGM_CHR_CONTROL, req, 3);
    CHECK(fk.n_sent == 1 && fk.sent[0].n == 19 && fk.sent[0].p[0] == 0x4b && crc_ok(fk.sent[0].p, 19));
    CHECK(((fk.sent[0].p[14] << 8) | fk.sent[0].p[13]) != 180);
    cgm_on_disconnect(&c);
}

/* ---- a G6 session in active mode: CGMBLEKit logs in itself ----------------------- */

static void send_cmd(cgm_t *c, const uint8_t *p, size_t n)
{
    uint8_t m[32];
    memcpy(m, p, n);
    uint16_t crc = cgm_crc16(m, n);
    m[n] = (uint8_t)crc;
    m[n + 1] = (uint8_t)(crc >> 8);
    cgm_on_write(c, CGM_CHR_CONTROL, m, n + 2);
}

static void test_g6_active(void)
{
    static cgm_t c;
    cgm_state_t st;
    memset(&fk, 0, sizeof fk);
    fk.now = 1800000000;
    cgm_state_fresh(&st, CGM_G6, "8G1234", fk.now);
    cgm_init(&c, &st, &fio);
    cgm_tick(&c);
    connect(&c);

    /* AuthRequestTx 01 token 02; read: 03 hash(token) challenge. */
    uint8_t tok[10] = {0x01, 1, 2, 3, 4, 5, 6, 7, 8, 0x02}, v[32], h[8];
    cgm_on_write(&c, CGM_CHR_AUTH, tok, sizeof tok);
    size_t n = cgm_on_read(&c, CGM_CHR_AUTH, v, sizeof v);
    CHECK(n == 17 && v[0] == 0x03);
    cgm_g6_hash("8G1234", tok + 1, h);
    CHECK(memcmp(v + 1, h, 8) == 0);
    /* AuthChallengeTx 04 hash(challenge); read: 05 01 01. */
    uint8_t ch[9] = {0x04};
    cgm_g6_hash("8G1234", v + 9, ch + 1);
    cgm_on_write(&c, CGM_CHR_AUTH, ch, sizeof ch);
    n = cgm_on_read(&c, CGM_CHR_AUTH, v, sizeof v);
    CHECK_BYTES(v, n, AUTH_OK, 3);

    /* Subscribing to control sends nothing unasked in active mode. */
    clear_sent();
    cgm_on_subscribe(&c, CGM_CHR_CONTROL, true);
    CHECK(fk.n_sent == 0);

    /* Start the sensor 5 seconds after activation (startSensor). */
    fk.now += 10;
    uint8_t start[9] = {0x26, 5};
    send_cmd(&c, start, 9);
    CHECK(fk.n_sent == 1 && fk.sent[0].p[0] == 0x27 && fk.sent[0].n == 17 && crc_ok(fk.sent[0].p, 17));
    CHECK(c.st.session_start == c.st.activated + 5);

    clear_sent();
    send_cmd(&c, (const uint8_t *)"\x24", 1);
    send_cmd(&c, (const uint8_t *)"\x30", 1);
    send_cmd(&c, (const uint8_t *)"\x32", 1);
    send_cmd(&c, (const uint8_t *)"\x4a", 1);
    CHECK(fk.n_sent == 4);
    CHECK(fk.sent[0].p[0] == 0x25 && fk.sent[0].n == 16 && crc_ok(fk.sent[0].p, 16));
    CHECK(fk.sent[1].p[0] == 0x31 && fk.sent[1].n == 16 && crc_ok(fk.sent[1].p, 16));
    CHECK(fk.sent[2].p[0] == 0x33 && fk.sent[2].n == 19 && crc_ok(fk.sent[2].p, 19));
    CHECK(fk.sent[3].p[0] == 0x4b && fk.sent[3].n == 19);
    CHECK(c.sent_glucose);

    /* Calibrate to 110 once warmed up: the calibration data says so. */
    cgm_skip_warmup(&c);
    clear_sent();
    uint8_t cal[7] = {0x34, 110, 0, 20, 0, 0, 0};
    send_cmd(&c, cal, 7);
    CHECK(fk.n_sent == 1 && fk.sent[0].p[0] == 0x35 && fk.sent[0].n == 5 && crc_ok(fk.sent[0].p, 5));
    CHECK(fk.sent[0].p[2] == 0x06); /* started without a code: the second calibration still needed */
    send_cmd(&c, (const uint8_t *)"\x32", 1);
    CHECK(fk.n_sent == 2 && le16(fk.sent[1].p + 11) == 110 && le32(fk.sent[1].p + 13) == 20);

    /* A wrong challenge answer is refused (on the receiver slot: the phone's has this reading). */
    tok[9] = 0x01;
    cgm_on_write(&c, CGM_CHR_AUTH, tok, sizeof tok);
    cgm_on_read(&c, CGM_CHR_AUTH, v, sizeof v);
    uint8_t bad[9] = {0x04};
    cgm_on_write(&c, CGM_CHR_AUTH, bad, sizeof bad);
    n = cgm_on_read(&c, CGM_CHR_AUTH, v, sizeof v);
    CHECK(n == 3 && v[0] == 0x05 && v[1] != 0x01);

    /* Stop the sensor: no session. */
    clear_sent();
    uint8_t stop[5] = {0x28, 50};
    send_cmd(&c, stop, 5);
    CHECK(fk.n_sent == 1 && fk.sent[0].p[0] == 0x29 && le32(fk.sent[0].p + 7) == 0xffffffff);
    CHECK(cgm_current_state(&c.st, fk.now) == CGM_STATE_STOPPED);

    /* Disconnect message. */
    int d = fk.disconnects;
    cgm_on_write(&c, CGM_CHR_CONTROL, (const uint8_t *)"\x09", 1);
    CHECK(fk.disconnects == d + 1);
}

/* ---- G6 sensor codes: with a code, factory calibrated; without, two calibrations ---- */

/* A start at transmitter time `t`, with the code's values or none. */
static void g6_start(cgm_t *c, uint32_t t, const char *code)
{
    uint8_t m[15] = {0x26};
    m[1] = (uint8_t)t;
    m[2] = (uint8_t)(t >> 8);
    m[3] = (uint8_t)(t >> 16);
    m[4] = (uint8_t)(t >> 24);
    uint16_t a = 0, b = 0;
    if (code && !cgm_g6_code_values(code, &a, &b)) {
        a = 1234; /* no code's values */
        b = 5678;
    }
    m[9] = (uint8_t)a;
    m[10] = (uint8_t)(a >> 8);
    m[11] = (uint8_t)b;
    m[12] = (uint8_t)(b >> 8);
    send_cmd(c, m, code ? 15 : 9);
}

static uint8_t g6_calibrate(cgm_t *c, uint16_t g)
{
    clear_sent();
    uint8_t cal[7] = {0x34, (uint8_t)g, (uint8_t)(g >> 8)};
    uint32_t t = (uint32_t)(fk.now - c->st.activated);
    memcpy(cal + 3, &t, 4);
    send_cmd(c, cal, 7);
    return fk.n_sent == 1 && fk.sent[0].p[0] == 0x35 ? fk.sent[0].p[2] : 0xff;
}

static void test_g6_codes(void)
{
    static cgm_t c;
    cgm_state_t st;
    memset(&fk, 0, sizeof fk);
    fk.now = 1800000000;
    cgm_state_fresh(&st, CGM_G6, "8G1234", fk.now);
    /* A new sensor carries one of the published codes. */
    uint16_t a, b;
    CHECK(strlen(st.code) == 4 && cgm_g6_code_values(st.code, &a, &b));
    CHECK(cgm_g6_code_values("5915", &a, &b) && a == 3100 && b == 3600);
    CHECK(!cgm_g6_code_values("1234", &a, &b) && !cgm_g6_code_values("0000", &a, &b));
    cgm_init(&c, &st, &fio);
    connect(&c);

    /* Values no code stands for: refused (info 03), no session. */
    send_cmd(&c, (const uint8_t *)"\x28\x01\0\0\0", 5);
    clear_sent();
    g6_start(&c, 10, "1234");
    CHECK(fk.n_sent == 1 && fk.sent[0].p[0] == 0x27 && fk.sent[0].p[2] == 0x03 && crc_ok(fk.sent[0].p, 17));
    CHECK(cgm_current_state(&c.st, fk.now) == CGM_STATE_STOPPED);

    /* With this sensor's code: warm-up, then readings with no calibration. */
    char code[5];
    memcpy(code, c.st.code, 5);
    clear_sent();
    g6_start(&c, 20, code);
    CHECK(fk.n_sent == 1 && fk.sent[0].p[2] == 0x01 && c.st.start_mode == CGM_G6_START_CODE);
    CHECK(g6_calibrate(&c, 120) == 0x0E); /* warming up: not ready */
    cgm_skip_warmup(&c);
    CHECK(cgm_current_state(&c.st, fk.now) == CGM_STATE_OK);

    /* Stopped: the next sensor has a code, and a calibration is refused. */
    send_cmd(&c, (const uint8_t *)"\x28\x30\0\0\0", 5);
    CHECK(strlen(c.st.code) == 4 && g6_calibrate(&c, 120) == 0x0B);

    /* Without a code: after warm-up, first then second calibration, then readings. */
    fk.now += 600;
    g6_start(&c, (uint32_t)(fk.now - c.st.activated), NULL);
    CHECK(c.st.start_mode == CGM_G6_START_NO_CODE);
    cgm_skip_warmup(&c);
    CHECK(cgm_current_state(&c.st, fk.now) == CGM_STATE_G6_FIRST_CALIBRATION);
    CHECK(g6_calibrate(&c, 20) == 0x08); /* out of range: rejected, still needs the first */
    CHECK(cgm_current_state(&c.st, fk.now) == CGM_STATE_G6_FIRST_CALIBRATION);
    CHECK(g6_calibrate(&c, 130) == 0x06);
    CHECK(cgm_current_state(&c.st, fk.now) == CGM_STATE_G6_SECOND_CALIBRATION);
    CHECK(g6_calibrate(&c, 128) == 0x00);
    CHECK(cgm_current_state(&c.st, fk.now) == CGM_STATE_OK);
    /* A day on: a calibration is due (readings still shown), and one clears it. */
    fk.now += 24 * 3600;
    CHECK(cgm_current_state(&c.st, fk.now) == CGM_STATE_G6_NEEDS_CALIBRATION);
    CHECK(g6_calibrate(&c, 110) == 0x00 && cgm_current_state(&c.st, fk.now) == CGM_STATE_OK);
}

/* ---- G6 slots: the phone app and a watch in the same window ---------------------- */

/* Logs in on `slot` (active mode). False if the transmitter hung up instead. */
static bool login(cgm_t *c, const char *id, uint8_t slot)
{
    int d = fk.disconnects;
    uint8_t tok[10] = {0x01, 9, 8, 7, 6, 5, 4, 3, 2, slot}, v[32];
    cgm_on_write(c, CGM_CHR_AUTH, tok, sizeof tok);
    if (fk.disconnects != d) {
        return false;
    }
    size_t n = cgm_on_read(c, CGM_CHR_AUTH, v, sizeof v);
    uint8_t ch[9] = {0x04};
    cgm_g6_hash(id, v + 9, ch + 1);
    cgm_on_write(c, CGM_CHR_AUTH, ch, sizeof ch);
    n = cgm_on_read(c, CGM_CHR_AUTH, v, sizeof v);
    return n == 3 && v[1] == 0x01;
}

static bool read_glucose(cgm_t *c)
{
    clear_sent();
    send_cmd(c, (const uint8_t *)"\x30", 1);
    return find(CGM_CHR_CONTROL, 0x31, 0) >= 0;
}

static void test_g6_slots(void)
{
    static cgm_t c;
    cgm_state_t st;
    memset(&fk, 0, sizeof fk);
    fk.now = 1800000000;
    cgm_state_fresh(&st, CGM_G6, "8G1234", fk.now);
    cgm_init(&c, &st, &fio);
    cgm_skip_warmup(&c);
    run(&c, CGM_READING_INTERVAL); /* a fresh window */
    CHECK(fk.advertising);

    /* The phone app (slot 2) first. When it lets go, the transmitter is there for the watch. */
    connect(&c);
    CHECK(login(&c, "8G1234", 0x02) && read_glucose(&c));
    cgm_on_disconnect(&c);
    run(&c, 1);
    CHECK(fk.advertising);
    /* The phone again: its slot has the reading, so it is let go at once. */
    connect(&c);
    CHECK(!login(&c, "8G1234", 0x02));
    cgm_on_disconnect(&c);
    run(&c, 1);
    CHECK(fk.advertising);
    /* The watch (slot 1) gets the same reading. Then nothing is left to give. */
    connect(&c);
    CHECK(login(&c, "8G1234", 0x01) && read_glucose(&c));
    CHECK(c.st.delivered_rx == c.st.delivered);
    cgm_on_disconnect(&c);
    run(&c, 1);
    CHECK(!fk.advertising);

    /* The next window: the watch first, then the phone, whose slot is due all window. */
    for (int i = 0; i < CGM_READING_INTERVAL && !fk.advertising; i++) {
        run(&c, 1);
    }
    connect(&c);
    CHECK(login(&c, "8G1234", 0x01) && read_glucose(&c));
    cgm_on_disconnect(&c);
    run(&c, 20);
    CHECK(fk.advertising);
    connect(&c);
    CHECK(login(&c, "8G1234", 0x02) && read_glucose(&c));
    cgm_on_disconnect(&c);
    run(&c, 1);
    CHECK(!fk.advertising);

    /* The watch as rockit's does it: it subscribes to the control messages
     * first (the reading is pushed, as to a passive client) and then logs in
     * on the receiver slot. The phone app's slot keeps its turn. */
    for (int i = 0; i < CGM_READING_INTERVAL && !fk.advertising; i++) {
        run(&c, 1);
    }
    connect(&c);
    clear_sent();
    cgm_on_subscribe(&c, CGM_CHR_CONTROL, true);
    CHECK(find(CGM_CHR_CONTROL, 0x4f, 0) >= 0);
    CHECK(login(&c, "8G1234", 0x01) && read_glucose(&c));
    CHECK(c.st.delivered_rx != c.st.delivered);
    cgm_on_disconnect(&c);
    run(&c, 1);
    CHECK(fk.advertising);
    connect(&c);
    CHECK(login(&c, "8G1234", 0x02));
    CHECK(read_glucose(&c));
    cgm_on_disconnect(&c);
    run(&c, 1);
    CHECK(!fk.advertising);
    /* A passive client that never logs in: the phone app's session, so its slot. */
    for (int i = 0; i < CGM_READING_INTERVAL && !fk.advertising; i++) {
        run(&c, 1);
    }
    uint32_t app = c.st.delivered;
    connect(&c);
    cgm_on_subscribe(&c, CGM_CHR_CONTROL, true);
    cgm_on_disconnect(&c);
    CHECK(c.st.delivered != app);
    run(&c, 70); /* past this window */

    /* No watch at all: after the phone, the receiver slot's chance is short. */
    for (int i = 0; i < CGM_READING_INTERVAL && !fk.advertising; i++) {
        run(&c, 1);
    }
    connect(&c);
    CHECK(login(&c, "8G1234", 0x02) && read_glucose(&c));
    cgm_on_disconnect(&c);
    run(&c, 1);
    CHECK(fk.advertising);
    run(&c, 10);
    CHECK(!fk.advertising);
}

static void test_status(void)
{
    static cgm_t c;
    cgm_state_t st;
    memset(&fk, 0, sizeof fk);
    fk.now = 1800000000;
    cgm_state_fresh(&st, CGM_G7, NULL, fk.now);
    cgm_init(&c, &st, &fio);
    cgm_tick(&c);
    char js[1800];
    size_t n = cgm_status_json(&c, js, sizeof js);
    CHECK(n > 0 && js[0] == '{' && js[n - 1] == '}');
    CHECK(strstr(js, "\"kind\":7") && strstr(js, "\"name\":\"DXCM"));
    /* The board's clock, for the page's next-reading countdown. */
    char want_now[32];
    snprintf(want_now, sizeof want_now, "\"now\":%lld,", (long long)fk.now);
    CHECK(strstr(js, want_now) != NULL);
    /* In warm-up the reading has no glucose: no trend and no change. */
    CHECK(strstr(js, "\"trend\":null,\"delta\":null}"));
    /* The last reading's trend as sent, and the change from the one before:
     * a 2 mg/dL/min wave: 5 minutes in, 30 degrees on, it has risen 10 and slopes 17 tenths. */
    cgm_skip_warmup(&c);
    cgm_set_glucose(&c, 120, 20);
    run(&c, 2 * CGM_READING_INTERVAL);
    cgm_status_json(&c, js, sizeof js);
    char want[48];
    const cgm_reading_t *l1 = &c.st.hist[c.st.n_hist - 1], *l0 = &c.st.hist[c.st.n_hist - 2];
    snprintf(want, sizeof want, "\"trend\":%d,\"delta\":%d}", l1->trend, l1->glucose - l0->glucose);
    CHECK(strstr(js, "\"state\":6,") && strstr(js, want));
    /* A missed reading between: the change is not known. */
    c.st.hist[c.st.n_hist - 2].seq -= 1;
    cgm_status_json(&c, js, sizeof js);
    snprintf(want, sizeof want, "\"trend\":%d,\"delta\":null}", l1->trend);
    CHECK(strstr(js, want));
    cgm_new_sensor(&c, CGM_G6, "81AB7Q");
    CHECK(c.st.kind == CGM_G6 && strcmp(c.st.id, "81AB7Q") == 0 && c.st.n_hist == 0);
    cgm_new_sensor(&c, CGM_OFF, NULL);
    cgm_tick(&c);
    CHECK(!fk.advertising);
}

static void test_person(void);

/* ---- the panel's force buttons ------------------------------------------------------- */

static void test_g6_force(void)
{
    static cgm_t c;
    cgm_state_t st;
    memset(&fk, 0, sizeof fk);
    fk.now = 1800000000;
    cgm_state_fresh(&st, CGM_G6, "81AB7Q", fk.now);
    cgm_init(&c, &st, &fio);
    cgm_skip_warmup(&c);
    /* Flat (trend 0), so this holds however Fixed mode moves a value with a trend. */
    cgm_set_glucose(&c, 100, 0);
    run(&c, 3 * 3600); /* history full */
    CHECK(c.st.hist[c.st.n_hist - 1].glucose == 100);
    /* The phone has what there is, so the forced readings are all it asks for. */
    connect(&c);
    cgm_on_subscribe(&c, CGM_CHR_AUTH, true);
    cgm_on_subscribe(&c, CGM_CHR_CONTROL, true);
    cgm_on_disconnect(&c);
    uint32_t seq = c.st.hist[c.st.n_hist - 1].seq;
    int distinct = 0, last_g = -1;
    for (int k = 0; k < 8; k++) {
        cgm_force_advertise(&c);
        CHECK(fk.advertising);
        cgm_force_reading(&c);
        const cgm_reading_t *r = &c.st.hist[c.st.n_hist - 1];
        CHECK(r->seq == seq + 1 + (uint32_t)k && r->glucose >= 40 && r->glucose <= 400);
        CHECK(r->t == (uint32_t)fk.now);
        distinct += r->glucose != last_g;
        last_g = r->glucose;
        connect(&c);
        clear_sent();
        cgm_on_subscribe(&c, CGM_CHR_AUTH, true);
        cgm_on_subscribe(&c, CGM_CHR_CONTROL, true);
        cgm_on_subscribe(&c, CGM_CHR_BACKFILL, true);
        int g = find(CGM_CHR_CONTROL, 0x4f, 0);
        CHECK(g >= 0 && le16(fk.sent[g].p + 10) == r->glucose);
        int frames = 0;
        for (int i = 0; i < fk.n_sent; i++) {
            frames += fk.sent[i].chr == CGM_CHR_BACKFILL;
        }
        CHECK(frames == 0 || k > 0); /* nothing else was missed on the first */
        cgm_on_disconnect(&c);
    }
    /* Stop advertising: even with a reading due, until the next one. */
    cgm_force_reading(&c);
    CHECK(fk.advertising);
    cgm_stop_advertise(&c);
    CHECK(!fk.advertising);
    run(&c, 5);
    CHECK(!fk.advertising);
    cgm_force_advertise(&c);
    CHECK(fk.advertising);
    cgm_stop_advertise(&c);
    CHECK(!fk.advertising);
    CHECK(distinct >= 6); /* random, not the same each time */
    /* The schedule goes on after them, with a later reading. */
    run(&c, CGM_READING_INTERVAL);
    CHECK(c.st.hist[c.st.n_hist - 1].seq > seq + 8);
}

/* ---- G6 battery, Anubis and the battery level ------------------------------------ */

static void test_g6_battery_anubis(void)
{
    static cgm_t c;
    cgm_state_t st;
    uint8_t m[12];
    memset(&fk, 0, sizeof fk);
    fk.now = 1800000000;
    cgm_state_fresh(&st, CGM_G6, "81AB7Q", fk.now);
    cgm_init(&c, &st, &fio);

    /* The frame G6SensorKit's own test decodes: 3.16 V, 3.03 V, 717, 31 days, 36 C. */
    c.st.activated = fk.now - 31 * 86400;
    size_t n = cgm_g6_battery_msg(&c.st, fk.now, m);
    const uint8_t want[12] = {0x23, 0x00, 0x3c, 0x01, 0x2f, 0x01, 0xcd, 0x02, 0x1f, 0x24, 0x7b, 0xae};
    CHECK(n == 12 && memcmp(m, want, 12) == 0);
    CHECK(crc_ok(m, 12));

    /* Levels: battery B at or under 2.75 V is low, 2.70 V very low, and the status says so. */
    cgm_set_battery(&c, CGM_BATTERY_LOW);
    cgm_g6_battery_msg(&c.st, fk.now, m);
    CHECK(le16(m + 4) == 275 && le16(m + 2) == 300 && m[1] == 0x81);
    cgm_set_battery(&c, CGM_BATTERY_VERY_LOW);
    cgm_g6_battery_msg(&c.st, fk.now, m);
    CHECK(le16(m + 4) == 270 && m[1] == 0x81);
    uint8_t g[16];
    cgm_reading_t r = {.t = (uint32_t)fk.now, .seq = 1, .glucose = 100, .state = 6};
    cgm_g6_glucose_msg(&c.st, &r, 0x4f, g);
    CHECK(g[1] == 0x81 && crc_ok(g, 16));
    cgm_set_battery(&c, CGM_BATTERY_NORMAL);
    cgm_g6_glucose_msg(&c.st, &r, 0x4f, g);
    CHECK(g[1] == 0);

    /* Over the link: the battery request, and the version's lifetime. */
    cgm_new_sensor(&c, CGM_G6, "81AB7Q");
    CHECK(c.st.warmup_done - fk.now == 2 * 3600); /* stock */
    connect(&c);
    clear_sent();
    uint8_t req[2] = {0x22};
    send_cmd(&c, req, 1);
    CHECK(fk.n_sent == 1 && fk.sent[0].p[0] == 0x23 && fk.sent[0].n == 12 && crc_ok(fk.sent[0].p, 12));
    clear_sent();
    uint8_t ver[2] = {0x4a};
    send_cmd(&c, ver, 1);
    CHECK(fk.sent[0].n == 19 && le16(fk.sent[0].p + 13) == 90);
    cgm_on_disconnect(&c);

    /* Anubis: 180 days, and a warm-up of 50 minutes, even under way. */
    cgm_set_anubis(&c, true);
    CHECK(c.st.warmup_done - c.st.session_start == 50 * 60);
    connect(&c);
    clear_sent();
    send_cmd(&c, ver, 1);
    CHECK(le16(fk.sent[0].p + 13) == 180);
    cgm_on_disconnect(&c);
    cgm_new_sensor(&c, CGM_G6, "81AB7Q"); /* a new transmitter keeps the setting */
    CHECK(c.st.anubis && c.st.warmup_done - c.st.session_start == 50 * 60);
    run(&c, 49 * 60);
    CHECK(cgm_current_state(&c.st, fk.now) == CGM_STATE_WARMUP);
    run(&c, 2 * 60);
    CHECK(cgm_current_state(&c.st, fk.now) == CGM_STATE_OK);
    /* A warm-up already over is not started again by the toggle. */
    cgm_set_anubis(&c, false);
    CHECK(cgm_current_state(&c.st, fk.now) == CGM_STATE_OK);

    /* Anubis' third slot (0x03) is served like the receiver's, beside the phone app's. */
    cgm_set_anubis(&c, true);
    cgm_set_signal_loss(&c, false);
    run(&c, CGM_READING_INTERVAL);
    connect(&c);
    CHECK(login(&c, "81AB7Q", 0x02) && read_glucose(&c));
    cgm_on_disconnect(&c);
    run(&c, 1);
    connect(&c);
    CHECK(login(&c, "81AB7Q", 0x03) && read_glucose(&c));
    cgm_on_disconnect(&c);
}

/* ---- an app that reconnects at once must not keep a G6 advertising for ever ---------- */

static void test_g6_bounce_loop(void)
{
    static cgm_t c;
    cgm_state_t st;
    memset(&fk, 0, sizeof fk);
    fk.now = 1800000000;
    cgm_state_fresh(&st, CGM_G6, "8G1234", fk.now);
    cgm_init(&c, &st, &fio);
    cgm_skip_warmup(&c);
    run(&c, CGM_READING_INTERVAL);
    CHECK(fk.advertising);
    connect(&c);
    CHECK(login(&c, "8G1234", 0x02) && read_glucose(&c)); /* xDrip has this reading */
    cgm_on_disconnect(&c);
    /* ...and reconnects every 2 s, as xDrip does, with no receiver around. */
    int bounces = 0;
    for (int i = 0; i < 30; i++) {
        run(&c, 2);
        if (!fk.advertising) {
            break;
        }
        connect(&c);
        CHECK(!login(&c, "8G1234", 0x02));
        cgm_on_disconnect(&c);
        bounces++;
    }
    CHECK(!fk.advertising && bounces <= 2); /* two bounces, then no more waiting for a receiver */
}

/* xDrip on the board (2026-12): after its login it came back every ~2 s with no
 * login, took the pushed reading again and hung up; each link renewed the
 * receiver's grace, so the G6 advertised the whole window. */
static void test_g6_passive_reconnect_loop(void)
{
    static cgm_t c;
    cgm_state_t st;
    memset(&fk, 0, sizeof fk);
    fk.now = 1800000000;
    cgm_state_fresh(&st, CGM_G6, "8G1234", fk.now);
    cgm_init(&c, &st, &fio);
    cgm_skip_warmup(&c);
    run(&c, CGM_READING_INTERVAL);
    CHECK(fk.advertising);
    connect(&c);
    cgm_on_subscribe(&c, CGM_CHR_AUTH, true);
    cgm_on_subscribe(&c, CGM_CHR_CONTROL, true);
    CHECK(login(&c, "8G1234", 0x02));
    cgm_on_disconnect(&c);
    int links = 0;
    for (int i = 0; i < 30; i++) {
        run(&c, 1);
        if (!fk.advertising) {
            break;
        }
        connect(&c);
        cgm_on_subscribe(&c, CGM_CHR_AUTH, true);
        cgm_on_subscribe(&c, CGM_CHR_CONTROL, true);
        run(&c, 1);
        cgm_on_disconnect(&c); /* the phone hangs up: 0x213 */
        links++;
    }
    CHECK(!fk.advertising && links <= 2);
}

/* ---- iOS shares one link between the apps on a phone ------------------------------- */

static int count(cgm_chr_t chr, uint8_t op)
{
    int n = 0;
    for (int i = 0; i < fk.n_sent; i++) {
        n += fk.sent[i].chr == chr && fk.sent[i].n && fk.sent[i].p[0] == op;
    }
    return n;
}

static void g6_ready(cgm_t *c)
{
    cgm_state_t st;
    memset(&fk, 0, sizeof fk);
    fk.now = 1800000000;
    cgm_state_fresh(&st, CGM_G6, "8G1234", fk.now);
    cgm_init(c, &st, &fio);
    cgm_skip_warmup(c);
    run(c, CGM_READING_INTERVAL);
    connect(c);
    clear_sent();
}

/* Passive CGMBLEKit alone: the simulator plays the Dexcom app, a moment later. */
static void test_g6_lone_passive(void)
{
    static cgm_t c;
    g6_ready(&c);
    cgm_on_subscribe(&c, CGM_CHR_AUTH, true);
    CHECK(count(CGM_CHR_AUTH, 0x05) == 0); /* an app may still log in itself */
    run(&c, 2);
    CHECK(fk.n_sent == 1);
    CHECK_BYTES(fk.sent[0].p, fk.sent[0].n, AUTH_OK, 3);
    cgm_on_subscribe(&c, CGM_CHR_CONTROL, true);
    int t = find(CGM_CHR_CONTROL, 0x25, 0), g = find(CGM_CHR_CONTROL, 0x4f, 0);
    CHECK(t > 0 && g > t);
    run(&c, 5);
    CHECK(count(CGM_CHR_AUTH, 0x05) == 1);
}

/* xDrip (primary) logs in while Trio's CGMBLEKit (passive) watches the same
 * link: every answer is a notification both see, and the simulator adds no
 * 05 of its own. Trio subscribes to control on xDrip's 05, then sees the
 * glucose and time that xDrip asks for. */
static void test_g6_xdrip_with_observer(void)
{
    static cgm_t c;
    g6_ready(&c);
    cgm_on_subscribe(&c, CGM_CHR_AUTH, true); /* the first app's subscribe; the second's is not seen */
    uint8_t tok[10] = {0x01, 1, 2, 3, 4, 5, 6, 7, 8, 0x02};
    cgm_on_write(&c, CGM_CHR_AUTH, tok, sizeof tok);
    int a = find(CGM_CHR_AUTH, 0x03, 0);
    CHECK(a >= 0 && fk.sent[a].n == 17);
    if (a < 0) {
        return;
    }
    uint8_t want[8], ch[9] = {0x04};
    cgm_g6_hash("8G1234", tok + 1, want);
    CHECK_BYTES(fk.sent[a].p + 1, 8, want, 8);
    cgm_g6_hash("8G1234", fk.sent[a].p + 9, ch + 1);
    cgm_on_write(&c, CGM_CHR_AUTH, ch, sizeof ch);
    int ok = find(CGM_CHR_AUTH, 0x05, 0);
    CHECK(ok > a);
    if (ok < 0) {
        return;
    }
    CHECK_BYTES(fk.sent[ok].p, fk.sent[ok].n, AUTH_OK, 3);
    cgm_on_subscribe(&c, CGM_CHR_CONTROL, true);
    CHECK(count(CGM_CHR_CONTROL, 0x4f) == 0); /* the app asks for itself */
    send_cmd(&c, (const uint8_t *)"\x30", 1);
    send_cmd(&c, (const uint8_t *)"\x24", 1);
    CHECK(count(CGM_CHR_CONTROL, 0x31) == 1 && count(CGM_CHR_CONTROL, 0x25) == 1);
    run(&c, 3);
    CHECK(count(CGM_CHR_AUTH, 0x05) == 1);
    CHECK(c.st.delivered == c.st.hist[c.st.n_hist - 1].seq);
}

/* Sends a 0x50 backfill request for [start, end] with this id. */
static void request_backfill(cgm_t *c, uint8_t id, uint32_t start, uint32_t end)
{
    uint8_t m[18] = {0x50, 0x05, 0x02, id};
    m[4] = (uint8_t)start, m[5] = (uint8_t)(start >> 8), m[6] = (uint8_t)(start >> 16), m[7] = (uint8_t)(start >> 24);
    m[8] = (uint8_t)end, m[9] = (uint8_t)(end >> 8), m[10] = (uint8_t)(end >> 16), m[11] = (uint8_t)(end >> 24);
    send_cmd(c, m, sizeof m);
}

/* An app in active mode (the Watch) asks for backfill itself with 0x50: the
 * readings in its window come as frames with its id, then a 0x51 whose
 * window, length and CRC match them. A window with no readings gets an empty
 * 0x51. */
static void test_g6_backfill_request(void)
{
    static cgm_t c;
    cgm_state_t st;
    memset(&fk, 0, sizeof fk);
    fk.now = 1800000000;
    cgm_state_fresh(&st, CGM_G6, "8G1234", fk.now);
    cgm_init(&c, &st, &fio);
    cgm_skip_warmup(&c);
    cgm_set_glucose(&c, 100, 0);
    run(&c, 4 * CGM_READING_INTERVAL);
    CHECK(c.st.n_hist >= 4);
    if (c.st.n_hist < 4) {
        return;
    }
    connect(&c);
    CHECK(login(&c, "8G1234", 0x01) && read_glucose(&c));

    const cgm_reading_t *h = c.st.hist;
    int last = c.st.n_hist - 1, first = last - 3;
    uint32_t start = (uint32_t)(h[first].t - c.st.activated), end = (uint32_t)(h[last].t - c.st.activated);
    clear_sent();
    request_backfill(&c, 7, start, end);
    uint8_t buf[512];
    size_t total = 0;
    int frames = 0;
    for (int i = 0; i < fk.n_sent; i++) {
        if (fk.sent[i].chr == CGM_CHR_BACKFILL) {
            CHECK(fk.sent[i].p[0] == frames + 1 && fk.sent[i].p[1] == 7);
            memcpy(buf + total, fk.sent[i].p, fk.sent[i].n);
            total += fk.sent[i].n;
            frames++;
        }
    }
    int m = find(CGM_CHR_CONTROL, 0x51, 0);
    CHECK(frames >= 1 && m >= 0);
    if (m < 0) {
        return;
    }
    const uint8_t *bm = fk.sent[m].p;
    CHECK(fk.sent[m].n == 20 && crc_ok(bm, 20) && bm[3] == 7);
    CHECK(le32(bm + 4) == start && le32(bm + 8) == end);
    CHECK(le32(bm + 12) == total && le16(bm + 16) == cgm_crc16(buf, total));
    uint8_t data[512];
    size_t dn = 0;
    for (size_t off = 0; off < total;) {
        size_t fl = (total - off) >= 20 ? 20 : total - off;
        memcpy(data + dn, buf + off + 2, fl - 2);
        dn += fl - 2;
        off += fl;
    }
    CHECK((dn - 4) / 8 == 4);
    CHECK(le32(data + 4) == start && le32(data + 4 + 8 * 3) == end);
    CHECK(le16(data + 4 + 4) == h[first].glucose);

    /* A window before the session's readings: an empty 0x51, no frames. */
    clear_sent();
    request_backfill(&c, 8, 0, 1);
    CHECK(fk.n_sent == 1 && fk.sent[0].p[0] == 0x51 && crc_ok(fk.sent[0].p, 20));
    CHECK(fk.sent[0].p[3] == 8 && le32(fk.sent[0].p + 12) == 0);
    cgm_on_disconnect(&c);
}

/* ---- Fixed mode: a sine wave round the set value ------------------------------------ */

static void test_fixed_wave(void)
{
    static cgm_t c;
    cgm_state_t st;
    memset(&fk, 0, sizeof fk);
    fk.now = 1800000000;
    cgm_state_fresh(&st, CGM_G6, "81AB7Q", fk.now);
    cgm_init(&c, &st, &fio);
    cgm_skip_warmup(&c);
    cgm_set_glucose(&c, 100, 50);
    run(&c, 3 * 3600); /* history full */
    /* Its steepest slope the trend, +5 mg/dL/min: 100 +/- 48. */
    cgm_set_glucose(&c, 100, 50);
    int lo = 999, hi = 0, up = 0, down = 0;
    for (int m = 0; m < 12; m++) { /* a 60-minute wave, a reading every 5 */
        run(&c, CGM_READING_INTERVAL);
        const cgm_reading_t *r = &c.st.hist[c.st.n_hist - 1];
        lo = r->glucose < lo ? r->glucose : lo;
        hi = r->glucose > hi ? r->glucose : hi;
        up += r->trend > 0;
        down += r->trend < 0;
    }
    CHECK(hi >= 145 && hi <= 149 && lo >= 51 && lo <= 55);
    CHECK(up >= 4 && down >= 4 && c.st.glucose == 100); /* the trend follows the slope; the centre stays */
    /* Trend 0 holds the value flat. */
    cgm_set_glucose(&c, 120, 0);
    run(&c, 3 * CGM_READING_INTERVAL);
    CHECK(c.st.hist[c.st.n_hist - 1].glucose == 120 && c.st.hist[c.st.n_hist - 1].trend == 0);
}

/* ---- a save whose next reading is hours ahead heals itself ------------------------- */

static void test_next_reading_ahead(void)
{
    static cgm_t c;
    cgm_state_t st;
    memset(&fk, 0, sizeof fk);
    fk.now = 1800000000;
    cgm_state_fresh(&st, CGM_G6, "81AB7Q", fk.now);
    st.activated = fk.now - 3 * 86400;
    st.session_start = st.activated;
    st.warmup_done = st.activated;
    st.next_n = (uint32_t)(3 * 86400 / 60); /* counted in minutes, as a build with a 1-minute interval would save it */
    cgm_init(&c, &st, &fio);
    run(&c, 1);
    CHECK(c.st.n_hist == 1);
    CHECK(c.st.next_n <= (uint32_t)(3 * 86400 / CGM_READING_INTERVAL) + 1);
    run(&c, CGM_READING_INTERVAL);
    CHECK(c.st.n_hist == 2 && c.st.hist[1].t > c.st.hist[0].t);
}

void test_cgm_all(void)
{
    test_formats();
    test_g7();
    test_g6_passive();
    test_g6_active();
    test_g6_codes();
    test_g6_slots();
    test_g6_force();
    test_g6_bounce_loop();
    test_g6_passive_reconnect_loop();
    test_g6_lone_passive();
    test_g6_xdrip_with_observer();
    test_g6_backfill_request();
    test_g6_battery_anubis();
    test_fixed_wave();
    test_next_reading_ahead();
    test_status();
    test_person();
}

/* ---- the virtual person ------------------------------------------------------------------ */

static int64_t pump_total = -1;
static int64_t f_pump(void *ctx) { return pump_total; }
static int32_t f_utc(void *ctx) { return 0; }

static void person_days(cgm_insulin_t source, int days, int *lo, int *hi, double *mean, double *sd, int *tir,
                        int *below, int *changes, bool feed_basal)
{
    static cgm_t c;
    static cgm_io_t io;
    io = fio;
    io.utc_offset = f_utc;
    io.pump_insulin = f_pump;
    memset(&fk, 0, sizeof fk);
    fk.now = 1800000000 - 1800000000 % 86400; /* a midnight */
    pump_total = source == CGM_INSULIN_PUMP ? 0 : -1;
    cgm_state_t st;
    cgm_state_fresh(&st, CGM_G7, NULL, fk.now);
    cgm_init(&c, &st, &io);
    cgm_skip_warmup(&c);
    cgm_set_pattern(&c, CGM_PATTERN_PERSON, source, 45, 10, 80);
    double sum = 0, sq = 0;
    int n = 0, in = 0, low = 0, prev = -1;
    *lo = 1000;
    *hi = 0;
    *changes = 0;
    for (int s = 0; s < days * 86400; s++) {
        fk.now++;
        if (feed_basal && s % 45 == 0) {
            pump_total += 1; /* 0.80 U/h: one hundredth every 45 s */
        }
        cgm_tick(&c);
        if (c.st.n_hist && c.st.hist[c.st.n_hist - 1].seq != (uint32_t)prev) {
            const cgm_reading_t *r = &c.st.hist[c.st.n_hist - 1];
            prev = (int)r->seq;
            if (!r->glucose) {
                continue;
            }
            int g = r->glucose;
            *lo = g < *lo ? g : *lo;
            *hi = g > *hi ? g : *hi;
            sum += g;
            sq += (double)g * g;
            n++;
            in += g >= 70 && g <= 180;
            low += g < 70;
            *changes += r->trend != 0;
        }
    }
    *mean = sum / n;
    *sd = sqrt(sq / n - *mean * *mean);
    *tir = 100 * in / n;
    *below = 100 * low / n;
}

static void test_person(void)
{
    int lo, hi, tir, below, changes;
    double mean, sd;
    /* The person doses themselves: three days. */
    person_days(CGM_INSULIN_SELF, 3, &lo, &hi, &mean, &sd, &tir, &below, &changes, false);
    printf("  person, self-dosing, 3 days: %d-%d mg/dL, mean %.0f, SD %.0f, %d%% in 70-180, %d%% below 70\n", lo, hi,
           mean, sd, tir, below);
    CHECK(lo >= 40 && hi <= 400);
    CHECK(sd > 15);              /* it moves */
    CHECK(mean > 90 && mean < 220);
    CHECK(tir > 40);             /* a person, not a flat line, and not a disaster */
    CHECK(hi - lo > 80);
    CHECK(changes > 100);        /* the trend arrow moves */

    /* The pump delivers the basal need and nothing else: meals push it up,
     * nothing brings it down but the basal. */
    person_days(CGM_INSULIN_PUMP, 2, &lo, &hi, &mean, &sd, &tir, &below, &changes, true);
    printf("  person, pump basal only, 2 days: %d-%d mg/dL, mean %.0f, SD %.0f\n", lo, hi, mean, sd);
    CHECK(mean > 150); /* no meal insulin: high */

    /* No insulin at all: glucose climbs and stays high, as it would. */
    person_days(CGM_INSULIN_PUMP, 1, &lo, &hi, &mean, &sd, &tir, &below, &changes, false);
    printf("  person, no insulin, 1 day: %d-%d mg/dL, mean %.0f\n", lo, hi, mean);
    CHECK(hi >= 390);

    /* The panel's Set moves the person's own glucose: the readings carry on
     * from it, not from where the person was (stuck high above 400). */
    {
        static cgm_t c;
        static cgm_io_t io;
        io = fio;
        io.utc_offset = f_utc;
        io.pump_insulin = f_pump;
        memset(&fk, 0, sizeof fk);
        fk.now = 1800000000;
        pump_total = 0;
        cgm_state_t st;
        cgm_state_fresh(&st, CGM_G6, NULL, fk.now);
        cgm_init(&c, &st, &io);
        cgm_skip_warmup(&c);
        cgm_set_pattern(&c, CGM_PATTERN_PERSON, CGM_INSULIN_PUMP, 45, 10, 80);
        c.st.person.g_milli = 598000;
        cgm_set_glucose(&c, 120, 0);
        CHECK(c.st.person.g_milli == 120000);
        uint32_t seen = c.st.n_hist ? c.st.hist[c.st.n_hist - 1].seq : 0;
        int got = 0;
        for (int s = 0; s < 20 * 60 && !got; s++) {
            fk.now++;
            cgm_tick(&c);
            if (c.st.n_hist && c.st.hist[c.st.n_hist - 1].seq != seen && c.st.hist[c.st.n_hist - 1].glucose) {
                got = c.st.hist[c.st.n_hist - 1].glucose;
            }
        }
        printf("  person set to 120 from 598: next reading %d mg/dL\n", got);
        CHECK(got > 80 && got < 180);
    }

    /* The insulin acts as an AID expects (oref's and Loop's rapid-acting
     * curve: peak 75 minutes, gone by 6 hours). Two runs of the same person,
     * one with a 1 U bolus: the difference is the bolus's effect. */
    {
        static cgm_t c[2];
        static cgm_io_t io;
        io = fio;
        io.utc_offset = f_utc;
        io.pump_insulin = f_pump;
        double iob[2][5] = {{0}}, iob_basal = 0;
        int g[2][5] = {{0}};
        static const int at[5] = {60, 120, 240, 360, 0};
        for (int r = 0; r < 2; r++) {
            memset(&fk, 0, sizeof fk);
            fk.now = 1800000000 - 1800000000 % 86400 + 2 * 3600; /* 2 am: no meals for hours */
            pump_total = 0;
            cgm_state_t st;
            cgm_state_fresh(&st, CGM_G6, NULL, fk.now);
            st.person.rng = 12345;
            cgm_init(&c[r], &st, &io);
            cgm_skip_warmup(&c[r]);
            cgm_set_glucose(&c[r], 250, 0);
            cgm_set_pattern(&c[r], CGM_PATTERN_PERSON, CGM_INSULIN_PUMP, 40, 10, 80);
            c[r].st.person.drift = 0;
            c[r].st.person.planned_day = (fk.now) / 86400; /* no meals planned */
            memset(c[r].st.person.meals, 0, sizeof c[r].st.person.meals);
            run(&c[r], 60);
            if (r) {
                pump_total += 100; /* the bolus */
            }
            int k = 0;
            for (int m = 1; m <= 360; m++) {
                for (int s = 0; s < 60; s++) {
                    fk.now++;
                    pump_total += s == 0 && m % 3 == 0 ? 4 : 0; /* 0.80 U/h, the basal need */
                    cgm_tick(&c[r]);
                }
                if (m == at[k]) {
                    char js[1800];
                    cgm_status_json(&c[r], js, sizeof js);
                    const char *q = strstr(js, "\"iob\":");
                    iob[r][k] = q ? atof(q + 6) : -1;
                    q = strstr(js, "\"iobBasal\":");
                    iob_basal = q ? atof(q + 11) : -1;
                    g[r][k] = cgm_person_glucose(&c[r]);
                    k++;
                }
            }
        }
        double d60 = iob[1][0] - iob[0][0], d120 = iob[1][1] - iob[0][1], d240 = iob[1][2] - iob[0][2];
        printf("  1 U bolus, ISF 40: on board %.2f, %.2f, %.2f U at 1, 2, 4 h; lowered %d, %d, %d, %d mg/dL by 1, 2, 4, 6 h\n",
               d60, d120, d240, g[0][0] - g[1][0], g[0][1] - g[1][1], g[0][2] - g[1][2], g[0][3] - g[1][3]);
        CHECK(fabs(d60 - 0.765) < 0.04);  /* LoopKit's ExponentialInsulinModel(360, 75) */
        CHECK(fabs(d120 - 0.437) < 0.04);
        CHECK(fabs(d240 - 0.069) < 0.03);
        CHECK(abs((g[0][1] - g[1][1]) - 23) <= 3); /* 56 % of one ISF by 2 hours */
        CHECK(abs((g[0][3] - g[1][3]) - 40) <= 2); /* all of it by 6 hours */
        /* A steady 0.80 U/h keeps 0.80 / 60 × 121 minutes on board. */
        CHECK(fabs(iob_basal - 1.62) < 0.03);
    }

    /* The food names. */
    CHECK(strcmp(cgm_food_name(0), "porridge with banana") == 0);
}
