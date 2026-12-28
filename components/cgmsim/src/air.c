/*
 * A simulated i-SENS CareSens Air: see air.h and the README ("CareSens Air").
 *
 * The frames, their offsets and the C0 01 auth are ported from Juggluco
 * (Common/src/dex/java/tk/glucodata/AirGattCallback.java and
 * Common/src/main/cpp/air/{air.hpp,java.cpp}), Copyright (C) 2021 Jaap
 * Korthals Altes, GPL-3.0-or-later: Juggluco is the app side, so the sensor
 * side here is its mirror. Juggluco's vendor app key is NOT copied: the key
 * is entered on the panel or kept in NVS, and the tests use a made-up one.
 *
 * TEST EQUIPMENT ONLY: the raw values are made up (a synthetic mapping, not
 * the vendor's). Not medical advice.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "air.h"
#include "air_adc_table.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "dash.h" /* dash_random */
#include "mbedtls/aes.h"

#define BURST 6 /* notifications per air_service call */
#define AIR_ADV_GRACE 3 /* seconds a stopped advertising set may wait for its connect event */

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    put16(p, (uint16_t)v);
    put16(p + 2, (uint16_t)(v >> 16));
}

static void putf(uint8_t *p, float f)
{
    uint32_t v;
    memcpy(&v, &f, 4);
    put32(p, v);
}

static uint32_t get32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void logf_(air_t *a, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void logf_(air_t *a, const char *fmt, ...)
{
    if (!a->io->log) {
        return;
    }
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    a->io->log(a->io->ctx, buf);
}

/* The read-only guard: a state-changing command the sim was not set to take. */
static void guard(air_t *a, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void guard(air_t *a, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(a->guard_last, sizeof a->guard_last, fmt, ap);
    va_end(ap);
    a->guard_count++;
    logf_(a, "READ-ONLY GUARD: %s", a->guard_last);
}

uint16_t air_crc16(const uint8_t *p, size_t n)
{
    uint16_t crc = 0xffff;
    while (n--) {
        crc ^= (uint16_t)(*p++) << 8;
        for (int i = 0; i < 8; i++) {
            crc = (crc & 0x8000) ? (uint16_t)(crc << 1 ^ 0x1021) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

bool air_valid_serial(const char *s)
{
    size_t n = s ? strlen(s) : 0;
    if (n < 10 || n > AIR_SERIAL_LEN) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z'))) {
            return false;
        }
    }
    return true;
}

void air_name(const air_state_t *st, char out[16])
{
    size_t n = strlen(st->serial);
    snprintf(out, 16, "CSAir %.4s", n >= 4 ? st->serial + n - 4 : st->serial);
}

uint32_t air_sensor_time(const air_state_t *st, int64_t now)
{
    if (st->clock_synced) {
        return (uint32_t)(now + st->clock_offset);
    }
    return now > st->activated ? (uint32_t)(now - st->activated) : 0;
}

static uint32_t random_pin(void)
{
    uint32_t r;
    dash_random((uint8_t *)&r, sizeof r);
    return 100000 + r % 900000; /* six digits, no leading zero to lose */
}

void air_state_fresh(air_state_t *st, const char *serial, uint32_t pin, int64_t now)
{
    memset(st, 0, sizeof *st);
    st->version = AIR_STATE_VERSION;
    if (air_valid_serial(serial)) {
        snprintf(st->serial, sizeof st->serial, "%s", serial);
    } else {
        /* "ZZSIM" and 7 digits: no real sensor's serial (Juggluco's example
         * shape is "C1Q470A02339"). */
        uint32_t r;
        dash_random((uint8_t *)&r, sizeof r);
        snprintf(st->serial, sizeof st->serial, "ZZSIM%07u", (unsigned)(r % 10000000));
    }
    st->pin = pin >= 1 && pin <= 999999 ? pin : random_pin();
    st->sw = 15;
    dash_random(st->addr, 6);
    st->addr[5] |= 0xc0; /* a random static address */
    st->activated = now;
    st->device_changes = 1;
    st->refuse_previous = true;
    st->max_conns = 1;
    st->accept = AIR_ACCEPT_START | AIR_ACCEPT_TIME;
}

/* ---- frames ------------------------------------------------------------------ */

bool air_auth_frame(const uint8_t key[AIR_KEY_LEN], const char *serial, uint8_t out[AIR_AUTH_LEN])
{
    size_t n = strlen(serial);
    if (n < 6 || n >= 16) {
        return false; /* one AES block of ciphertext, as Juggluco's 18-byte frame */
    }
    uint8_t iv[16], in[16];
    memcpy(iv, serial + n - 6, 6);
    memcpy(iv + 6, serial + n - 6, 6);
    memcpy(iv + 12, serial + n - 4, 4);
    memcpy(in, serial, n);
    memset(in + n, (int)(16 - n), 16 - n); /* PKCS#7 */
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    int rc = mbedtls_aes_setkey_enc(&aes, key, 256);
    if (rc == 0) {
        rc = mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_ENCRYPT, 16, iv, in, out + 2);
    }
    mbedtls_aes_free(&aes);
    out[0] = 0xc0;
    out[1] = 0x01;
    return rc == 0;
}

static void info_crc(uint8_t out[AIR_INFO_LEN], bool corrupt)
{
    uint16_t crc = air_crc16(out, AIR_INFO_LEN - 2);
    if (corrupt) {
        crc ^= 0x5a5a;
    }
    out[AIR_INFO_LEN - 2] = (uint8_t)(crc >> 8); /* big-endian, as Juggluco reads it */
    out[AIR_INFO_LEN - 1] = (uint8_t)crc;
}

void air_info_blob(const air_state_t *st, bool corrupt, uint8_t out[AIR_INFO_LEN])
{
    /* Juggluco's SensorInfo layout (java.cpp) for the first 72 bytes; made-up
     * values, then filler. None of it is a real sensor's factory data. */
    memset(out, 0, AIR_INFO_LEN);
    out[0] = 3;          /* sensorVersion */
    putf(out + 1, (float)AIR_ADC_BASE); /* ycept: the synthetic mapping's, not the vendor's */
    putf(out + 5, 5.0f);    /* slope100: inside the vendor calculation's range (2.5-8.1) */
    putf(out + 9, AIR_ADC_PER_MGDL_X100 / 100.0f); /* slope: the synthetic mapping's */
    putf(out + 13, 0.99f);  /* r2 */
    putf(out + 17, 60.0f);  /* t90 */
    putf(out + 21, 1.0f);   /* slope_ratio */
    memcpy(out + 25, "SIMLOT0001", 10);
    memcpy(out + 35, st->serial, strlen(st->serial) < 12 ? strlen(st->serial) : 12);
    memcpy(out + 47, "991231", 6); /* expiration */
    put16(out + 53, 7200);         /* stabilizationInterval */
    put16(out + 55, AIR_INTERVAL); /* cgmDataInterval */
    /* The next four are the vendor app 1.2.18's own defaults for these fields
     * (it stores them and acts on none; their units are not stated). */
    put16(out + 57, 300);          /* bleAdvInterval */
    out[59] = 10;                  /* bleAdvDuration */
    out[60] = 18;                  /* age */
    put16(out + 61, 1);            /* allowedList */
    putf(out + 63, 500.0f);        /* maxGlucose */
    putf(out + 67, 40.0f);         /* minGlucose */
    /* mCLibraryVersion: 2. From 2 an app takes the 72 + 157 + 205 bytes
     * (air_info_chunks); above 2 the vendor app 1.2.18 asks for an app update
     * and hangs up. */
    out[71] = 2;
    for (int i = 72; i < AIR_INFO_LEN - 2; i++) {
        out[i] = (uint8_t)(i * 7);
    }
    info_crc(out, corrupt);
}

void air_replay_info_blob(const air_replay_t *rp, bool corrupt, uint8_t out[AIR_INFO_LEN])
{
    for (int i = 0; i < AIR_INFO_LEN - 2; i++) {
        out[i] = (uint8_t)(i * 7);
    }
    memcpy(out, rp->info, rp->info_len);
    info_crc(out, corrupt);
}

const uint16_t air_info_chunks[5] = {72, 157, 205, 205, 87};

uint16_t air_adc(const air_rec_t *r, int i)
{
    /* Sample i of 30 (10 s apart) on a straight line from the record before's
     * glucose to this one's, plus a little deterministic noise. */
    int32_t g10 = (int32_t)r->g0 * 10 + ((int32_t)r->glucose - (int32_t)r->g0) * 10 * (i + 1) / AIR_SAMPLES;
    uint32_t x = r->seq * 2654435761u ^ (uint32_t)(i + 1) * 40503u;
    x ^= x >> 13;
    x *= 0x5bd1e995u;
    x ^= x >> 15;
    int noise = (int)(x % 9) - 4;
    int32_t v = (int32_t)air_adc_of(r->seq, g10) + noise;
    return (uint16_t)(v < 0 ? 0 : v > 65535 ? 65535 : v);
}

int air_adc_band(uint32_t seq)
{
    if (seq < AIR_ADC_BAND_FIRST) {
        return 0;
    }
    uint32_t b = 1 + (seq - AIR_ADC_BAND_FIRST) / AIR_ADC_BAND_STEP;
    return b >= AIR_ADC_BANDS ? AIR_ADC_BANDS - 1 : (int)b;
}

uint16_t air_adc_of(uint32_t seq, int32_t g10)
{
    const uint16_t *row = air_adc_table[air_adc_band(seq)];
    const int32_t n = AIR_ADC_TABLE_HI - AIR_ADC_TABLE_LO;
    int32_t k10 = g10 - AIR_ADC_TABLE_LO * 10; /* tenths above the table's first mg/dL */
    int32_t k = k10 < 0 ? 0 : k10 >= n * 10 ? n - 1 : k10 / 10; /* the segment, ends extended */
    int32_t a = row[k], b = row[k + 1];
    int32_t v = a + (b - a) * (k10 - k * 10) / 10;
    return (uint16_t)(v < 0 ? 0 : v > 65535 ? 65535 : v);
}

size_t air_record_frame(const air_state_t *st, const air_rec_t *r, uint8_t out[AIR_RECORD_LEN])
{
    /* AirData (air.hpp): C5 01, error, r_count, a_count(4), misc(4), seq(4),
     * time(4), battery(2), temperature x100 (2), 30 x u16. */
    memset(out, 0, AIR_RECORD_LEN);
    out[0] = 0xc5;
    out[1] = 0x01;
    out[2] = 0;  /* deviceErrorCode */
    out[3] = 1;  /* r_count */
    put32(out + 4, st->n_rec);
    put32(out + 8, 0);
    put32(out + 12, r->seq);
    put32(out + 16, r->t);
    /* Battery, a raw 12-bit reading (made up). The vendor app 1.2.18 reads it
     * as raw / 4095 x 8.6 V and ends the sensor after three records at or
     * under 2.6 V (about 1238): 3000 is about 6.3 V. */
    put16(out + 20, 3000);
    put16(out + 22, 3350); /* 33.50 C */
    for (int i = 0; i < AIR_SAMPLES; i++) {
        put16(out + 24 + 2 * i, air_adc(r, i));
    }
    return AIR_RECORD_LEN;
}

size_t air_replay_frame(const air_state_t *st, const air_replay_t *rp, const air_rec_t *r,
                        uint8_t out[AIR_RECORD_LEN])
{
    air_record_frame(st, r, out);
    air_replay_rec_t rr;
    if (air_replay_record(rp, r->seq, &rr)) {
        put16(out + 22, rr.temp_c100);
        for (int i = 0; i < AIR_SAMPLES; i++) {
            put16(out + 24 + 2 * i, rr.adc[i]);
        }
    }
    return AIR_RECORD_LEN;
}

/* ---- the session ------------------------------------------------------------------ */

bool air_replaying(const air_t *a)
{
    return a->st.replay && a->replay_data;
}

static void save(air_t *a)
{
    if (a->io->save) {
        a->io->save(a->io->ctx, &a->st);
    }
}

static bool notifying(const air_t *a, int conn, air_chr_t chr)
{
    return a->conn[conn].used && (a->conn[conn].notify & (1u << chr));
}

static void send(air_t *a, int conn, air_chr_t chr, const uint8_t *p, size_t n)
{
    if (!notifying(a, conn, chr)) {
        logf_(a, "link %d: not subscribed to %d, %u bytes not sent", conn, (int)chr, (unsigned)n);
        return;
    }
    if (a->conn[conn].mtu && n + 3 > a->conn[conn].mtu) {
        logf_(a, "link %d: %u bytes do not fit the MTU %u: cut short", conn, (unsigned)n, a->conn[conn].mtu);
    }
    a->io->send(a->io->ctx, conn, chr, p, n);
}

static int n_used(const air_t *a)
{
    int n = 0;
    for (int i = 0; i < AIR_CONNS; i++) {
        n += a->conn[i].used;
    }
    return n;
}

static void advertise(air_t *a, bool on)
{
    if (a->advertising == on) {
        return;
    }
    a->advertising = on;
    char name[16];
    air_name(&a->st, name);
    a->io->advertise(a->io->ctx, on, name, a->st.addr);
}

static bool same_peer(const air_peer_t *x, const air_peer_t *y)
{
    return x->type == y->type && memcmp(x->val, y->val, 6) == 0;
}

static bool session_over(const air_t *a)
{
    return a->st.ended || a->io->now(a->io->ctx) - a->st.activated >= AIR_SESSION;
}

int air_burst_second(const air_state_t *st)
{
    /* The second its records are made at (air.c's store: the start plus a
     * whole number of 5 minutes), so a record is there when its minute's
     * burst begins. */
    int64_t s = st->activated % AIR_BURST_PERIOD;
    return (int)(s < 0 ? s + AIR_BURST_PERIOD : s);
}

/* Inside this sensor's advertising burst at now (s), or not in burst mode. */
static bool in_burst(const air_t *a, int64_t now)
{
    if (!a->burst) {
        return true;
    }
    int64_t into = (now - air_burst_second(&a->st)) % AIR_BURST_PERIOD;
    if (into < 0) {
        into += AIR_BURST_PERIOD;
    }
    return into < AIR_BURST_LEN;
}

void air_init(air_t *a, const air_state_t *st, const air_io_t *io, bool on)
{
    memset(a, 0, sizeof *a);
    a->st = *st;
    a->io = io;
    a->on = on;
    a->hang_up = true;
    a->burst = true;
    for (int i = 0; i < AIR_CONNS; i++) {
        a->conn[i].info_pos = -1;
    }
}

void air_set_key(air_t *a, const uint8_t key[AIR_KEY_LEN])
{
    a->key_set = key != NULL;
    if (key) {
        memcpy(a->key, key, AIR_KEY_LEN);
    } else {
        memset(a->key, 0, AIR_KEY_LEN);
    }
}

void air_tick(air_t *a)
{
    if (!a->on) {
        advertise(a, false);
        return;
    }
    /* A connection the controller started but that never came up (bench,
     * 2026-12-05: 0x3E, the link failed to establish) ends the advertising
     * set, and no connect event follows. Give a real connection a moment to
     * arrive, then advertise again. */
    if (a->advertising && a->io->adv_active && !a->io->adv_active(a->io->ctx)) {
        int64_t now = a->io->now(a->io->ctx);
        if (!a->adv_lost_since) {
            a->adv_lost_since = now;
        } else if (now - a->adv_lost_since >= AIR_ADV_GRACE) {
            logf_(a, "advertising had stopped with no connection (one that never came up?): advertising again");
            a->advertising = false;
            a->adv_lost_since = 0;
        }
    } else {
        a->adv_lost_since = 0;
    }
    /* Advertise while there is room for a link: in the sensor's minute burst
     * (a->burst), or all the time. */
    bool room = !a->signal_loss && n_used(a) < (a->st.max_conns ? a->st.max_conns : 1);
    advertise(a, room && in_burst(a, a->io->now(a->io->ctx)));
}

static void push_record(air_t *a, int c, const air_rec_t *r)
{
    uint8_t f[AIR_RECORD_LEN];
    if (air_replaying(a)) {
        air_replay_frame(&a->st, a->replay_data, r, f);
    } else {
        air_record_frame(&a->st, r, f);
    }
    send(a, c, AIR_CHR_RECORDS, f, sizeof f);
}

void air_service(air_t *a)
{
    for (int c = 0; c < AIR_CONNS; c++) {
        air_conn_t *k = &a->conn[c];
        int budget = BURST;
        /* The sensor info: C2 01 then C2 02 chunks, then C2 03. */
        while (k->used && k->info_pos >= 0 && budget > 0) {
            uint8_t blob[AIR_INFO_LEN], f[2 + 242];
            if (air_replaying(a)) {
                air_replay_info_blob(a->replay_data, a->st.crc_error, blob);
            } else {
                air_info_blob(&a->st, a->st.crc_error, blob);
            }
            /* The chunk this byte falls in (72, 157, 205, 205, 87), cut
             * shorter only if the MTU is too small for it. */
            size_t room = k->mtu > 8 ? (size_t)k->mtu - 3 - 2 : 20;
            if (room > 242) {
                room = 242;
            }
            size_t chunk_end = 0;
            for (int i = 0; i < 5; i++) {
                chunk_end += air_info_chunks[i];
                if ((size_t)k->info_pos < chunk_end) {
                    break;
                }
            }
            if (k->info_pos < AIR_INFO_LEN && chunk_end - (size_t)k->info_pos < room) {
                room = chunk_end - (size_t)k->info_pos;
            } else if (k->info_pos < AIR_INFO_LEN && chunk_end - (size_t)k->info_pos > room) {
                logf_(a, "link %d: MTU %u splits a sensor-info chunk: an app copying 72/157/205 will not rebuild it",
                      c, k->mtu);
            }
            if (k->info_pos >= AIR_INFO_LEN) {
                f[0] = 0xc2;
                f[1] = 0x03;
                send(a, c, AIR_CHR_CONTROL, f, 2);
                k->info_pos = -1;
                logf_(a, "link %d: sensor info sent%s", c, a->st.crc_error ? " (with a wrong CRC: panel switch)" : "");
                break;
            }
            size_t n = AIR_INFO_LEN - (size_t)k->info_pos;
            if (n > room) {
                n = room;
            }
            f[0] = 0xc2;
            f[1] = k->info_pos == 0 ? 0x01 : 0x02;
            memcpy(f + 2, blob + k->info_pos, n);
            send(a, c, AIR_CHR_CONTROL, f, n + 2);
            k->info_pos = (int16_t)(k->info_pos + (int16_t)n);
            budget--;
        }
        /* Records after send_after, oldest first. */
        while (k->used && k->send_left && budget > 0) {
            const air_rec_t *r = NULL;
            for (int i = 0; i < a->st.n_rec; i++) {
                if (a->st.rec[i].seq > k->send_after) {
                    r = &a->st.rec[i];
                    break;
                }
            }
            if (!r) {
                k->send_left = 0;
                break;
            }
            push_record(a, c, r);
            k->send_after = r->seq;
            k->send_left--;
            budget--;
            if (!k->send_left) {
                logf_(a, "link %d: records sent up to %u", c, (unsigned)r->seq);
                k->done_at = a->io->now(a->io->ctx);
                k->quiet = 0;
            }
        }
        /* Records out, nothing queued, the central quiet for a few calls
         * (time for the last notification to go): hang up (setting; not a
         * held link that gets records pushed). */
        if (a->hang_up && !a->st.push_held && k->used && k->done_at && !k->send_left && k->info_pos < 0 &&
            budget == BURST && ++k->quiet >= AIR_HANG_UP_TICKS) {
            logf_(a, "link %d: records delivered: hanging up (one link per phone on this board)", c);
            k->done_at = 0;
            a->io->disconnect(a->io->ctx, c);
        }
    }
}

static uint16_t count_after(const air_t *a, uint32_t last);

/* What an app should show, in words ("123 mg/dL", "below range", ...). */
static const char *exp_words(const air_replay_exp_t *e, char *out, size_t cap)
{
    switch (e->kind) {
    case AIR_EXP_NUMBER:
        snprintf(out, cap, "%u mg/dL", (unsigned)e->value);
        break;
    case AIR_EXP_BELOW:
        snprintf(out, cap, "below range");
        break;
    case AIR_EXP_ABOVE:
        snprintf(out, cap, "above range");
        break;
    case AIR_EXP_STATE:
        snprintf(out, cap, "sensor state %u", (unsigned)e->value);
        break;
    default:
        snprintf(out, cap, "no reading");
        break;
    }
    return out;
}

bool air_shown_now(const air_t *a, char *out, size_t cap)
{
    if (!air_replaying(a)) {
        return false;
    }
    air_replay_exp_t e;
    const air_state_t *st = &a->st;
    if (st->n_rec && air_replay_expected(a->replay_data, st->rec[st->n_rec - 1].seq, &e)) {
        exp_words(&e, out, cap);
    } else {
        snprintf(out, cap, st->n_rec ? "not in the recording" : "no record yet");
    }
    return true;
}

static void store(air_t *a, uint32_t seq, uint16_t glucose, uint16_t g0)
{
    air_state_t *st = &a->st;
    int64_t made = st->activated + (int64_t)(seq - 1) * AIR_INTERVAL; /* as the glucose model's reading */
    air_rec_t r = {.seq = seq, .t = air_sensor_time(st, made), .glucose = glucose, .g0 = g0};
    air_replay_rec_t rr;
    if (air_replaying(a) && air_replay_record(a->replay_data, seq, &rr)) {
        /* The recording's time, moved to this sensor's start. */
        r.t = (uint32_t)(st->activated + ((int64_t)rr.t - (int64_t)a->replay_data->start));
        r.glucose = r.g0 = 0;
    }
    if (st->n_rec == AIR_STORE) {
        memmove(st->rec, st->rec + 1, sizeof st->rec[0] * (AIR_STORE - 1));
        st->n_rec--;
    }
    st->rec[st->n_rec++] = r;
}

void air_add_reading(air_t *a, uint32_t seq, uint16_t glucose)
{
    air_state_t *st = &a->st;
    if (air_replaying(a)) {
        /* The glucose model's reading s is due at the start + 300 (s - 1);
         * the recording's record k is stamped start + 300 k: so k = s - 1. */
        if (seq <= 1) {
            return;
        }
        seq--;
        if (seq > a->replay_data->count) {
            if (st->last_seq < a->replay_data->count + 1) {
                logf_(a, "the recording has no more records (%u)", (unsigned)a->replay_data->count);
                st->last_seq = a->replay_data->count + 1;
            }
            return;
        }
    }
    if (!a->on || seq <= st->last_seq) {
        return;
    }
    if (session_over(a)) {
        st->last_seq = seq;
        return; /* an ended sensor records nothing */
    }
    uint16_t g0 = st->n_rec ? st->rec[st->n_rec - 1].glucose : glucose;
    /* The board was off or busy: a real sensor kept recording. Fill what fits
     * in 12 hours with the value now. */
    uint32_t from = st->last_seq + 1;
    if (seq - from >= AIR_STORE) {
        from = seq - AIR_STORE + 1;
    }
    for (uint32_t s = from; s <= seq; s++) {
        if (st->gap) {
            continue;
        }
        uint16_t g = s == seq ? glucose : g0;
        store(a, s, g, g0);
        g0 = g;
    }
    st->last_seq = seq;
    if (air_replaying(a)) {
        air_replay_exp_t e;
        char w[24];
        if (air_replay_expected(a->replay_data, seq, &e)) {
            logf_(a, "record %u: replayed; an app should show %s, calibration %s%s", (unsigned)seq, exp_words(&e, w, sizeof w),
                  air_cal_name(e.cal), st->gap ? " (gap switch: not stored)" : "");
        } else {
            logf_(a, "record %u: replayed (this recording has no expected values)%s", (unsigned)seq,
                  st->gap ? " (gap switch: not stored)" : "");
        }
    } else {
        logf_(a, "record %u: %u mg/dL as synthetic ADC%s", (unsigned)seq, glucose, st->gap ? " (gap switch: not stored)" : "");
    }
    save(a);
    /* A held link that asked for records before gets the new one (setting). */
    for (int c = 0; c < AIR_CONNS; c++) {
        air_conn_t *k = &a->conn[c];
        if (st->push_held && k->used && k->encrypted && k->asked && !k->key_failed) {
            k->send_left = count_after(a, k->send_after); /* all this link has not had */
        }
    }
}

bool air_on_connect(air_t *a, int conn, const air_peer_t *peer)
{
    if (conn < 0 || conn >= AIR_CONNS || !a->on) {
        return false;
    }
    /* The controller ended the set for this link; the radio must hear it
     * too, or it still wants the set and its watch starts it again 3 s into
     * the link (bench 2026-12-10). A real sensor is silent while linked; with
     * room for another link, air_tick advertises again in the next burst. */
    advertise(a, false);
    a->adv_lost_since = 0;
    int max = a->st.max_conns ? a->st.max_conns : 1;
    if (n_used(a) >= max) {
        logf_(a, "a second central connected while one is in: refused (one connection at a time)");
        return false;
    }
    air_conn_t *k = &a->conn[conn];
    memset(k, 0, sizeof *k);
    k->used = true;
    k->info_pos = -1;
    k->mtu = 23;
    if (peer) {
        k->peer = *peer;
    }
    logf_(a, "central connected (link %d, ..%02X)", conn, peer ? peer->val[0] : 0);
    return true;
}

void air_on_disconnect(air_t *a, int conn)
{
    if (conn < 0 || conn >= AIR_CONNS || !a->conn[conn].used) {
        return;
    }
    memset(&a->conn[conn], 0, sizeof a->conn[conn]);
    a->conn[conn].info_pos = -1;
    logf_(a, "central disconnected (link %d)", conn);
}

void air_on_mtu(air_t *a, int conn, uint16_t mtu)
{
    if (conn >= 0 && conn < AIR_CONNS && a->conn[conn].used) {
        a->conn[conn].mtu = mtu;
        if (mtu < AIR_RECORD_LEN + 3) {
            logf_(a, "link %d: MTU %u is too small for an 84-byte record", conn, mtu);
        }
    }
}

void air_on_subscribe(air_t *a, int conn, air_chr_t chr, bool on)
{
    if (conn < 0 || conn >= AIR_CONNS || !a->conn[conn].used || chr >= AIR_CHR_COUNT) {
        return;
    }
    if (on) {
        a->conn[conn].notify |= (uint16_t)(1u << chr);
    } else {
        a->conn[conn].notify &= (uint16_t)~(1u << chr);
    }
}

static bool was_previous(const air_t *a, const air_peer_t *p)
{
    for (int i = 0; i < a->st.n_prev; i++) {
        if (same_peer(&a->st.prev[i], p)) {
            return true;
        }
    }
    return false;
}

static void remember_previous(air_t *a, const air_peer_t *p)
{
    air_state_t *st = &a->st;
    if (was_previous(a, p)) {
        return;
    }
    if (st->n_prev == AIR_PREVIOUS) {
        memmove(st->prev, st->prev + 1, sizeof st->prev[0] * (AIR_PREVIOUS - 1));
        st->n_prev--;
    }
    st->prev[st->n_prev++] = *p;
}

void air_on_identity(air_t *a, int conn, const air_peer_t *id)
{
    if (conn < 0 || conn >= AIR_CONNS || !a->conn[conn].used || !id) {
        return;
    }
    air_conn_t *k = &a->conn[conn];
    k->id = *id;
    k->id_known = true;
    logf_(a, "link %d: ..%02X resolved to the identity ..%02X", conn, k->peer.val[0], id->val[0]);
}

/* Who the central is before any pairing: its identity if the radio resolved
 * its address, otherwise only the address it connected from. */
static const air_peer_t *link_peer(const air_conn_t *k)
{
    return k->id_known ? &k->id : &k->peer;
}

bool air_pair_allowed(air_t *a, int conn)
{
    if (conn < 0 || conn >= AIR_CONNS || !a->conn[conn].used) {
        return false;
    }
    const air_state_t *st = &a->st;
    const air_peer_t *p = link_peer(&a->conn[conn]);
    /* Only what is certain before the pairing; the identity check runs again
     * once it is done (air_on_encrypted). */
    if (st->bonded && same_peer(p, &st->peer)) {
        if (st->same_repair_counts && st->changes_used >= st->device_changes) {
            logf_(a, "pairing refused: the bond holder pairing again would use a change (%u of %u used)",
                  st->changes_used, st->device_changes);
            return false;
        }
    } else if (st->bonded) {
        if (st->refuse_previous && was_previous(a, p)) {
            logf_(a, "pairing refused: ..%02X held the bond before (switching back fails)", p->val[0]);
            return false;
        }
        if (st->changes_used >= st->device_changes) {
            logf_(a, "pairing refused: Device Change limit exceeded (%u of %u used)", st->changes_used,
                  st->device_changes);
            return false;
        }
    }
    return true;
}

bool air_may_pair(air_t *a, int conn)
{
    if (!air_pair_allowed(a, conn)) {
        return false;
    }
    a->conn[conn].pairing = true;
    logf_(a, "pairing: the PIN is %06u", (unsigned)a->st.pin);
    return true;
}

static air_bond_t decide(air_t *a, const air_peer_t *id, bool authenticated, bool new_pairing)
{
    air_state_t *st = &a->st;
    if (!authenticated) {
        return AIR_REFUSE_UNAUTH;
    }
    if (!new_pairing) {
        return st->bonded && same_peer(id, &st->peer) ? AIR_BOND_OK : AIR_REFUSE_STALE;
    }
    if (!st->bonded) {
        return AIR_BOND_FIRST;
    }
    if (same_peer(id, &st->peer)) {
        if (!st->same_repair_counts) {
            return AIR_BOND_SAME;
        }
        return st->changes_used < st->device_changes ? AIR_BOND_CHANGE : AIR_REFUSE_LIMIT;
    }
    if (st->refuse_previous && was_previous(a, id)) {
        return AIR_REFUSE_PREVIOUS;
    }
    return st->changes_used < st->device_changes ? AIR_BOND_CHANGE : AIR_REFUSE_LIMIT;
}

const char *air_bond_name(air_bond_t b)
{
    switch (b) {
    case AIR_BOND_OK: return "bond holder reconnected";
    case AIR_BOND_FIRST: return "first pairing";
    case AIR_BOND_SAME: return "bond holder paired again";
    case AIR_BOND_CHANGE: return "device change";
    case AIR_REFUSE_LIMIT: return "refused: Device Change limit exceeded";
    case AIR_REFUSE_PREVIOUS: return "refused: earlier bond holder (switching back fails)";
    case AIR_REFUSE_STALE: return "refused: keys this sensor does not hold";
    case AIR_REFUSE_UNAUTH: return "refused: paired without the PIN";
    }
    return "?";
}

air_bond_t air_on_encrypted(air_t *a, int conn, const air_peer_t *id, bool authenticated, bool new_pairing)
{
    if (conn < 0 || conn >= AIR_CONNS || !a->conn[conn].used) {
        return AIR_REFUSE_STALE;
    }
    air_state_t *st = &a->st;
    air_conn_t *k = &a->conn[conn];
    new_pairing = new_pairing || k->pairing;
    air_bond_t b = decide(a, id, authenticated, new_pairing);
    a->last_bond = b;
    a->last_bond_t = a->io->now(a->io->ctx);
    if (b >= AIR_REFUSE_LIMIT) {
        logf_(a, "link %d (..%02X): %s", conn, id->val[0], air_bond_name(b));
        if (a->io->forget_bond && !(st->bonded && same_peer(id, &st->peer))) {
            a->io->forget_bond(a->io->ctx, id); /* the keys it just made, or stale ones */
        }
        a->io->disconnect(a->io->ctx, conn);
        return b;
    }
    if (b == AIR_BOND_CHANGE && !same_peer(id, &st->peer)) {
        air_peer_t old = st->peer;
        remember_previous(a, &old);
        if (a->io->forget_bond) {
            a->io->forget_bond(a->io->ctx, &old);
        }
        /* The old holder's keys are gone: so is any link it still has. */
        for (int c = 0; c < AIR_CONNS; c++) {
            if (c != conn && a->conn[c].used && a->conn[c].encrypted) {
                a->io->disconnect(a->io->ctx, c);
            }
        }
    }
    if (b == AIR_BOND_CHANGE) {
        st->changes_used++;
    }
    if (b != AIR_BOND_OK) {
        st->bonded = true;
        st->peer = *id;
        save(a);
    }
    k->encrypted = true;
    k->pairing = false;
    logf_(a, "link %d (..%02X): %s", conn, id->val[0], air_bond_name(b));
    if (b == AIR_BOND_CHANGE) {
        logf_(a, "device changes used: %u of %u", st->changes_used, st->device_changes);
    }
    return b;
}

/* ---- commands ------------------------------------------------------------------ */

static void app_info(air_t *a, int c, const uint8_t *p, size_t n, int64_t now)
{
    air_state_t *st = &a->st;
    air_conn_t *k = &a->conn[c];
    if (session_over(a)) {
        static const uint8_t ended[2] = {0xcc, 0x02};
        logf_(a, "link %d: C0 01 answered with CC 02: the sensor has ended", c);
        send(a, c, AIR_CHR_CONTROL, ended, sizeof ended);
        return;
    }
    uint8_t check = 1;
    if (st->sw < 14) {
        a->key_check = AIR_KEY_LEGACY;
    } else if (!a->key_set) {
        a->key_check = AIR_KEY_SKIPPED;
        logf_(a, "link %d: no app key entered: the C0 01 key check is skipped", c);
    } else {
        uint8_t want[AIR_AUTH_LEN];
        bool ok = n == AIR_AUTH_LEN && air_auth_frame(a->key, st->serial, want) && memcmp(want, p, n) == 0;
        a->key_check = ok ? AIR_KEY_PASSED : AIR_KEY_FAILED;
        check = ok ? 1 : 0;
        k->key_failed = !ok;
        logf_(a, "link %d: C0 01 key check %s", c, ok ? "passed" : "FAILED: no records on this link");
    }
    uint8_t f[AIR_APPINFO_LEN] = {0xc0, 0x01};
    put32(f + 2, air_sensor_time(st, now));
    put32(f + 6, st->user_id);
    f[10] = AIR_SAMPLES;    /* DataCountPerSet */
    put16(f + 11, 10000);   /* AdcInterval: 10 s, in ms (Juggluco compares /5000 in seconds) */
    f[30] = 0;              /* QcResultFlag */
    f[31] = check;          /* KeyCheckResult (read from software 1.5) */
    /* From software 1.5 the vendor app 1.2.18 reads on to byte 40 (values it
     * only logs: zero here); before 1.5 the answer ends at byte 29. */
    send(a, c, AIR_CHR_CONTROL, f, st->sw >= 15 ? AIR_APPINFO_LEN : AIR_APPINFO_LEN_OLD);
}

static void start_info(air_t *a, int c, const uint8_t *p, size_t n, int64_t now)
{
    air_state_t *st = &a->st;
    uint32_t user = n >= 6 ? get32(p + 2) : 0;
    if (st->accept & AIR_ACCEPT_START) {
        st->user_id = user;
        if (!st->started) {
            st->started = true;
            logf_(a, "link %d: C0 02 start, user id %u", c, (unsigned)user);
        }
        save(a);
    } else {
        guard(a, "C0 02 (set app info / start, user id %u) not accepted: not applied", (unsigned)user);
    }
    uint8_t f[14] = {0xc0, 0x02};
    float eapp = 0.075f, vref = 1.50f; /* made up, inside the vendor calculation's ranges (eapp 0.0385-0.11295, vref 1.4-1.6) */
    if (air_replaying(a)) {
        eapp = a->replay_data->eapp;
        vref = a->replay_data->vref;
    }
    if (st->sw >= 13) {
        putf(f + 2, eapp);
        putf(f + 6, vref);
    } else {
        put32(f + 2, (uint32_t)(eapp * 1e7f));
        put32(f + 6, (uint32_t)(vref * 1e7f));
    }
    put32(f + 10, now > st->activated ? (uint32_t)(now - st->activated) : 0); /* elapsed */
    send(a, c, AIR_CHR_CONTROL, f, sizeof f);
}

static void time_sync(air_t *a, int c, const uint8_t *p, size_t n, int64_t now)
{
    air_state_t *st = &a->st;
    if (n < 6) {
        logf_(a, "link %d: C3 02 too short (%u bytes)", c, (unsigned)n);
        return;
    }
    uint32_t t = get32(p + 2);
    if (st->accept & AIR_ACCEPT_TIME) {
        st->clock_offset = (int64_t)t - now;
        st->clock_synced = true;
        save(a);
        logf_(a, "link %d: C3 02 time sync to %u (%+lld s from the board)", c, (unsigned)t,
              (long long)st->clock_offset);
    } else {
        guard(a, "C3 02 time sync to %u not accepted: not applied", (unsigned)t);
    }
    static const uint8_t ok[2] = {0xc3, 0x02};
    send(a, c, AIR_CHR_CONTROL, ok, sizeof ok);
}

static uint16_t count_after(const air_t *a, uint32_t last)
{
    uint16_t n = 0;
    for (int i = 0; i < a->st.n_rec; i++) {
        n += a->st.rec[i].seq > last;
    }
    return n;
}

static void control(air_t *a, int c, const uint8_t *p, size_t n, int64_t now)
{
    uint8_t op = p[0], sub = n > 1 ? p[1] : 0;
    if (op == 0xc0 && sub == 0x01) {
        app_info(a, c, p, n, now);
    } else if (op == 0xc0 && sub == 0x02) {
        start_info(a, c, p, n, now);
    } else if (op == 0xc2 && sub == 0x01) {
        a->conn[c].info_pos = 0;
    } else if (op == 0xc3 && sub == 0x02) {
        time_sync(a, c, p, n, now);
    } else if (op == 0xc6 || op == 0xcc || op == 0xcd) {
        guard(a, "%02X %02X (%s) from the central: not a command the sim accepts", op, sub,
              op == 0xc6 ? "set time / app info" : op == 0xcc ? "sensor end" : "transmitter reset");
    } else {
        guard(a, "unknown control command %02X %02X (%u bytes): ignored", op, sub, (unsigned)n);
    }
}

static void records(air_t *a, int c, const uint8_t *p, size_t n)
{
    air_conn_t *k = &a->conn[c];
    uint8_t op = p[0], sub = n > 1 ? p[1] : 0;
    if (k->key_failed) {
        logf_(a, "link %d: record request refused: the key check failed", c);
        return;
    }
    if (op == 0xc4 && sub == 0x01) {
        uint32_t last = n >= 6 ? get32(p + 2) : 0;
        uint16_t cnt = session_over(a) ? 0 : count_after(a, last);
        k->req_last = last;
        k->asked = true;
        uint8_t f[4] = {0xc4, 0x01};
        put16(f + 2, cnt);
        send(a, c, AIR_CHR_RECORDS, f, sizeof f);
        k->done_at = cnt ? 0 : a->io->now(a->io->ctx); /* nothing to send: done already */
        logf_(a, "link %d: C4 01 from %u: %u records", c, (unsigned)last, cnt);
    } else if (op == 0xc5 && sub == 0x01) {
        if (!k->asked) {
            logf_(a, "link %d: C5 01 before C4 01: nothing to send", c);
            return;
        }
        k->send_after = k->req_last;
        k->send_left = session_over(a) ? 0 : count_after(a, k->req_last);
    } else {
        guard(a, "unknown record command %02X %02X (%u bytes): ignored", op, sub, (unsigned)n);
    }
}

static void handshake(air_t *a, int c, const uint8_t *p, size_t n)
{
    if (n < 2 || p[0] != 0xc0 || p[1] != 0x03) {
        guard(a, "unknown handshake command %02X %02X: ignored", n ? p[0] : 0, n > 1 ? p[1] : 0);
        return;
    }
    uint8_t f[AIR_HANDSHAKE_LEN] = {0xc0, 0x03};
    /* Echo the app id the central sent (Juggluco: "csair", padded with zeros). */
    size_t id = n > 2 ? n - 2 : 0;
    if (id > AIR_HANDSHAKE_LEN - 3) {
        id = AIR_HANDSHAKE_LEN - 3;
    }
    memcpy(f + 2, p + 2, id);
    f[AIR_HANDSHAKE_LEN - 1] = a->st.handshake_result;
    logf_(a, "link %d: C0 03 handshake (%s sensor) answered %u", c, n >= AIR_HANDSHAKE_LEN && p[34] ? "unused" : "used",
          a->st.handshake_result);
    send(a, c, AIR_CHR_HANDSHAKE, f, sizeof f);
}

int air_on_write(air_t *a, int conn, air_chr_t chr, const uint8_t *p, size_t n)
{
    if (conn < 0 || conn >= AIR_CONNS || !a->conn[conn].used || n < 1) {
        return AIR_WRITE_IGNORED;
    }
    if (air_chr_secure(chr) && !a->conn[conn].encrypted) {
        logf_(a, "link %d: write to %d before the bond: insufficient authentication", conn, (int)chr);
        return AIR_WRITE_AUTH;
    }
    int64_t now = a->io->now(a->io->ctx);
    a->conn[conn].last_rx = now;
    a->conn[conn].quiet = 0;
    switch (chr) {
    case AIR_CHR_CONTROL: control(a, conn, p, n, now); break;
    case AIR_CHR_RECORDS: records(a, conn, p, n); break;
    case AIR_CHR_HANDSHAKE: handshake(a, conn, p, n); break;
    default: return AIR_WRITE_IGNORED;
    }
    return AIR_WRITE_OK;
}

size_t air_on_read(air_t *a, int conn, air_chr_t chr, uint8_t *out, size_t cap)
{
    char sw[8];
    snprintf(sw, sizeof sw, "%u.%u", a->st.sw / 10, a->st.sw % 10);
    const char *s;
    switch (chr) {
    case AIR_CHR_INFO1: s = "SIM"; break;
    case AIR_CHR_MODEL: s = "SIM-AIR"; break; /* not a real model number */
    case AIR_CHR_SERIAL: s = a->st.serial; break;
    case AIR_CHR_FW: s = "500.300.1.5"; break;
    case AIR_CHR_HW: s = "1.0"; break;
    case AIR_CHR_SW: s = sw; break;
    case AIR_CHR_MANUFACTURER: s = "ESP-Sim (simulated)"; break;
    default: return 0;
    }
    size_t n = strlen(s);
    if (n > cap) {
        n = cap;
    }
    memcpy(out, s, n);
    return n;
}

/* ---- the control panel ------------------------------------------------------------ */

static void hang_up_all(air_t *a)
{
    for (int c = 0; c < AIR_CONNS; c++) {
        if (a->conn[c].used) {
            a->io->disconnect(a->io->ctx, c);
        }
    }
}

void air_new_sensor(air_t *a, const char *serial, uint32_t pin)
{
    hang_up_all(a);
    advertise(a, false);
    if (a->st.bonded && a->io->forget_bond) {
        a->io->forget_bond(a->io->ctx, &a->st.peer);
    }
    air_state_t old = a->st;
    air_state_fresh(&a->st, serial, pin, a->io->now(a->io->ctx));
    /* The panel's settings carry over to the new sensor; its bond does not. */
    if (old.version == AIR_STATE_VERSION) {
        a->st.device_changes = old.device_changes;
        a->st.refuse_previous = old.refuse_previous;
        a->st.same_repair_counts = old.same_repair_counts;
        a->st.max_conns = old.max_conns ? old.max_conns : 1;
        a->st.accept = old.accept;
        a->st.push_held = old.push_held;
        a->st.sw = old.sw ? old.sw : 15;
    }
    a->key_check = AIR_KEY_NONE;
    a->guard_count = 0;
    a->guard_last[0] = 0;
    save(a);
    char name[16];
    air_name(&a->st, name);
    logf_(a, "new CareSens Air (simulated) %s, PIN %06u", name, (unsigned)a->st.pin);
}

void air_set_on(air_t *a, bool on)
{
    a->on = on;
    if (!on) {
        hang_up_all(a);
        advertise(a, false);
    }
}

void air_set_signal_loss(air_t *a, bool on)
{
    a->signal_loss = on;
    if (on) {
        hang_up_all(a);
    }
}

void air_set_pin(air_t *a, uint32_t pin)
{
    if (pin >= 1 && pin <= 999999) {
        a->st.pin = pin;
        save(a);
    }
}

void air_set_switches(air_t *a, bool gap, bool crc_error, bool ended)
{
    a->st.gap = gap;
    a->st.crc_error = crc_error;
    a->st.ended = ended;
    save(a);
}

void air_set_hang_up(air_t *a, bool on)
{
    a->hang_up = on;
    logf_(a, "hang up after the records: %s", on ? "on" : "off");
}

void air_set_burst(air_t *a, bool on)
{
    a->burst = on;
    if (on) {
        logf_(a, "advertising: a burst of %d s each minute at second %d, as the sensor", AIR_BURST_LEN,
              air_burst_second(&a->st));
    } else {
        logf_(a, "advertising: always (no burst)");
    }
}

void air_set_rules(air_t *a, uint8_t device_changes, bool refuse_previous, bool same_repair_counts, uint8_t max_conns)
{
    a->st.device_changes = device_changes;
    a->st.refuse_previous = refuse_previous;
    a->st.same_repair_counts = same_repair_counts;
    a->st.max_conns = max_conns >= 2 ? 2 : 1;
    save(a);
}

void air_set_behaviour(air_t *a, uint8_t sw, uint8_t accept, bool push_held, uint8_t handshake_result)
{
    if (sw >= 10 && sw <= 19) {
        a->st.sw = sw;
    }
    a->st.accept = accept & (AIR_ACCEPT_START | AIR_ACCEPT_TIME);
    a->st.push_held = push_held;
    a->st.handshake_result = handshake_result <= 3 ? handshake_result : 0;
    save(a);
}

void air_forget_bond(air_t *a, bool reset_changes)
{
    if (a->st.bonded) {
        if (a->io->forget_bond) {
            a->io->forget_bond(a->io->ctx, &a->st.peer);
        }
    }
    /* An empty slot: the next pairing is a first one, from any central. */
    a->st.bonded = false;
    memset(&a->st.peer, 0, sizeof a->st.peer);
    if (reset_changes) {
        a->st.changes_used = 0;
        a->st.n_prev = 0;
    }
    hang_up_all(a);
    save(a);
    logf_(a, "bond slot emptied%s", reset_changes ? ", device-change counter reset" : "");
}

void air_set_replay_data(air_t *a, const air_replay_t *r)
{
    a->replay_data = r;
    if (a->st.replay && !r) {
        logf_(a, "this Air was replaying a recording, and this firmware has none: synthetic values instead");
    }
}

bool air_start_replay(air_t *a, uint16_t ahead)
{
    if (!a->replay_data) {
        return false;
    }
    air_state_t *st = &a->st;
    if (ahead > AIR_STORE - 1) {
        ahead = AIR_STORE - 1;
    }
    st->replay = true;
    st->activated = a->io->now(a->io->ctx) - (int64_t)ahead * AIR_INTERVAL;
    st->clock_synced = true; /* the recording's times are Unix times */
    st->clock_offset = 0;
    st->n_rec = 0;
    st->last_seq = 0;
    save(a);
    logf_(a, "replaying the built-in recording (%u records), started %u records ago",
          (unsigned)a->replay_data->count, ahead);
    return true;
}

void air_reset(air_t *a)
{
    static const uint8_t reset[2] = {0xcd, 0x02};
    for (int c = 0; c < AIR_CONNS; c++) {
        if (a->conn[c].used) {
            send(a, c, AIR_CHR_CONTROL, reset, sizeof reset);
        }
    }
    logf_(a, "transmitter reset (CD 02)");
    air_forget_bond(a, false);
}

static void peer_text(const air_peer_t *p, char out[24])
{
    snprintf(out, 24, "%02X:%02X:%02X:%02X:%02X:%02X", p->val[5], p->val[4], p->val[3], p->val[2], p->val[1],
             p->val[0]);
}

size_t air_status_json(const air_t *a, char *out, size_t cap)
{
    const air_state_t *st = &a->st;
    static const char *const checks[] = {"none", "passed", "failed", "skipped", "legacy"};
    char name[16], peer[24] = "", addr[24];
    air_name(st, name);
    air_peer_t own = {1, {0}};
    memcpy(own.val, st->addr, 6);
    peer_text(&own, addr);
    if (st->bonded) {
        peer_text(&st->peer, peer);
    }
    uint32_t first = st->n_rec ? st->rec[0].seq : 0, last = st->n_rec ? st->rec[st->n_rec - 1].seq : 0;
    char guard_esc[sizeof a->guard_last];
    size_t g = 0;
    for (const char *s = a->guard_last; *s && g + 1 < sizeof guard_esc; s++) {
        guard_esc[g++] = (*s == '"' || *s == '\\') ? '\'' : *s;
    }
    guard_esc[g] = 0;
    /* The newest record's expected output (AIRRPL2 replays), or null. */
    char exp_json[112] = "null";
    air_replay_exp_t e;
    if (air_replaying(a) && st->n_rec && air_replay_expected(a->replay_data, st->rec[st->n_rec - 1].seq, &e)) {
        char w[24];
        snprintf(exp_json, sizeof exp_json, "{\"seq\":%u,\"show\":\"%s\",\"trend\":%d,\"calibration\":\"%s\"}",
                 (unsigned)st->rec[st->n_rec - 1].seq, exp_words(&e, w, sizeof w), e.trend, air_cal_name(e.cal));
    }
    int n = snprintf(out, cap,
                     "{\"serial\":\"%s\",\"name\":\"%s\",\"addr\":\"%s\",\"pin\":\"%06u\",\"sw\":\"%u.%u\",\"bonded\":%s,"
                     "\"bondPeer\":\"%s\",\"changesUsed\":%u,\"deviceChanges\":%u,\"previous\":%u,"
                     "\"refusePrevious\":%s,\"sameRepairCounts\":%s,\"maxConns\":%u,\"conns\":%d,"
                     "\"keySet\":%s,\"keyCheck\":\"%s\",\"lastBond\":\"%s\",\"lastBondT\":%lld,"
                     "\"stored\":%u,\"firstSeq\":%u,\"lastSeq\":%u,\"clockSynced\":%s,\"started\":%s,"
                     "\"acceptStart\":%s,\"acceptTime\":%s,\"pushHeld\":%s,\"handshakeResult\":%u,"
                     "\"gap\":%s,\"crcError\":%s,\"ended\":%s,\"guardCount\":%u,\"guardLast\":\"%s\","
                     "\"replay\":%s,\"replayAvailable\":%s,\"replayRecords\":%u,\"hangUp\":%s,"
                     "\"burst\":%s,\"burstSecond\":%d,\"expected\":%s,\"advertising\":%s}",
                     st->serial, name, addr, (unsigned)st->pin, st->sw / 10, st->sw % 10, st->bonded ? "true" : "false",
                     peer, st->changes_used, st->device_changes, st->n_prev, st->refuse_previous ? "true" : "false",
                     st->same_repair_counts ? "true" : "false", st->max_conns ? st->max_conns : 1, n_used(a),
                     a->key_set ? "true" : "false", checks[a->key_check <= 4 ? a->key_check : 0],
                     a->last_bond_t ? air_bond_name(a->last_bond) : "", (long long)a->last_bond_t, st->n_rec,
                     (unsigned)first, (unsigned)last, st->clock_synced ? "true" : "false",
                     st->started ? "true" : "false", (st->accept & AIR_ACCEPT_START) ? "true" : "false",
                     (st->accept & AIR_ACCEPT_TIME) ? "true" : "false", st->push_held ? "true" : "false",
                     st->handshake_result, st->gap ? "true" : "false", st->crc_error ? "true" : "false",
                     session_over(a) ? "true" : "false", a->guard_count, guard_esc, air_replaying(a) ? "true" : "false",
                     a->replay_data ? "true" : "false", a->replay_data ? (unsigned)a->replay_data->count : 0u,
                     a->hang_up ? "true" : "false", a->burst ? "true" : "false", air_burst_second(st), exp_json,
                     (a->io->adv_active ? a->io->adv_active(a->io->ctx) : a->advertising) ? "true" : "false");
    return n < 0 || (size_t)n >= cap ? 0 : (size_t)n;
}
