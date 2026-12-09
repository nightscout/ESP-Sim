/*
 * Host tests for the Medtrum patch's record log: the records a real patch
 * writes, when it writes them, and how GET_RECORD answers. The layouts are
 * Rockit's pump-medtrum parser (record.rs); the moments are its bench notes
 * (HANDOVER-medtrum-record-log.md). Synthetic values only.
 *
 * Offsets below are into the decoded answer: 6 bytes of response header
 * (size, command, sequence, index, code), then the record: 0xAA, ?, type, ?,
 * serial(4), patch id(2), sequence(2), data from 18.
 */
#include <stdio.h>
#include <string.h>

#include "medtrum.h"
#include "test.h"

int failures, checks;

#define T0 301989888u /* the clock set at activation: after the 2020 floor */
#define PATCH 0x1234
#define D 18 /* where a record's data starts in the decoded answer */

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int64_t clock_ms;
static uint8_t seq;

/* Sends one command and decodes its answer. */
static medtrum_packet_t send(medtrum_patch_t *p, uint8_t cmd, const uint8_t *content, size_t len)
{
    medtrum_frag_t frags[MEDTRUM_FRAGS_MAX];
    int n = medtrum_patch_handle(p, cmd, seq++, content, len, frags, MEDTRUM_FRAGS_MAX);
    medtrum_packet_t pkt;
    medtrum_decode_init(&pkt, cmd);
    for (int i = 0; i < n; i++) {
        medtrum_decode(&pkt, frags[i].data, frags[i].len);
    }
    CHECK(n > 0 && !pkt.failed && medtrum_complete(&pkt));
    return pkt;
}

static medtrum_packet_t read_record(medtrum_patch_t *p, uint16_t index, uint16_t patch_id)
{
    uint8_t req[4] = {(uint8_t)index, (uint8_t)(index >> 8), (uint8_t)patch_id, (uint8_t)(patch_id >> 8)};
    return send(p, MEDTRUM_CMD_GET_RECORD, req, sizeof req);
}

/* Lets `seconds` pass on the patch clock, ticking every 10 s. */
static void pass(medtrum_patch_t *p, uint32_t seconds)
{
    for (uint32_t s = 0; s < seconds; s += 10) {
        clock_ms += (seconds - s >= 10 ? 10 : seconds - s) * 1000;
        medtrum_patch_tick(p, clock_ms);
    }
}

static void set_time(medtrum_patch_t *p, uint32_t t)
{
    uint8_t c[5] = {2, (uint8_t)t, (uint8_t)(t >> 8), (uint8_t)(t >> 16), (uint8_t)(t >> 24)};
    send(p, MEDTRUM_CMD_SET_TIME, c, sizeof c);
}

static void set_temp(medtrum_patch_t *p, uint16_t rate, uint16_t minutes)
{
    uint8_t c[5] = {6, (uint8_t)rate, (uint8_t)(rate >> 8), (uint8_t)minutes, (uint8_t)(minutes >> 8)};
    send(p, MEDTRUM_CMD_SET_TEMP_BASAL, c, sizeof c);
}

static void set_bolus(medtrum_patch_t *p, uint16_t pulses)
{
    uint8_t c[4] = {1, (uint8_t)pulses, (uint8_t)(pulses >> 8), 0};
    send(p, MEDTRUM_CMD_SET_BOLUS, c, sizeof c);
}

/* A filled patch whose clock is set to T0, then activated on a one-entry
 * schedule of 1.00 U/h (20 pulses an hour). */
static void activated(medtrum_patch_t *p)
{
    medtrum_patch_init(p, (uint8_t[]){0x4A, 0x12, 0xD8, 0x28});
    medtrum_patch_set_patch_id(p, (uint8_t[]){0x34, 0x12, 0, 0});
    medtrum_patch_set_reservoir(p, 4000); /* 200 U */
    medtrum_patch_set_state(p, MEDTRUM_STATE_FILLED);
    clock_ms = 1000000;
    seq = 0;
    medtrum_patch_tick(p, clock_ms); /* records the wall clock */
    set_time(p, T0);
    uint8_t activate[] = {0, 12, 1, 6, 0, 0, 30, 32, 3, 16, 14, 0, 0, 1, 1, 0x00, 0x40, 0x01};
    send(p, MEDTRUM_CMD_ACTIVATE, activate, sizeof activate);
}

/* A basal record's fields. */
static void check_basal(const medtrum_packet_t *pkt, uint8_t type, uint8_t reason, uint32_t start, uint32_t end,
                        uint16_t rate, uint16_t delivered)
{
    CHECK(pkt->response_code == MEDTRUM_RESPONSE_OK);
    CHECK(pkt->len == 6 + 12 + 16 + 5);
    if (pkt->len < D + 16) {
        return;
    }
    const uint8_t *d = pkt->data + D;
    CHECK(pkt->data[8] == MEDTRUM_REC_BASAL);
    CHECK(rd32(d) == start);
    CHECK(rd32(d + 4) == end);
    CHECK(d[8] == type);
    CHECK(d[9] == reason);
    CHECK(rd16(d + 10) == rate);
    CHECK(rd16(d + 12) == delivered);
}

/* 1: activation. The first clock set is #1, a time sync from the unset
 * power-up clock; the status advertises it. */
static void test_activation(void)
{
    medtrum_patch_t p;
    activated(&p);
    CHECK(medtrum_log_newest(&p) == 1);
    CHECK(p.status.storage_sequence == 1);
    CHECK(p.status.storage_patch_id == PATCH);
    CHECK(p.status.mask & MEDTRUM_MASK_STORAGE);

    medtrum_packet_t r = read_record(&p, 1, PATCH);
    CHECK(r.response_code == MEDTRUM_RESPONSE_OK);
    CHECK(r.len == 6 + 12 + 16 + 5);
    CHECK(r.data[8] == MEDTRUM_REC_TIME_SYNC);
    CHECK(rd32(r.data + D) < MEDTRUM_TIME_SANE_FLOOR); /* before */
    CHECK(rd32(r.data + D + 4) == T0);                 /* after */
}

/* 2: a temp basal set and cancelled. The scheduled segment ends at the temp
 * basal's start, then the temp basal's own segment with what the reservoir
 * lost. */
static void test_temp_cancelled(void)
{
    medtrum_patch_t p;
    activated(&p);
    pass(&p, 1800); /* 30 min at 1.00 U/h: 10 pulses */
    uint16_t before_temp = p.status.reservoir;
    CHECK(before_temp == 4000 - 10);
    set_temp(&p, 40, 60); /* 2.00 U/h for an hour */
    pass(&p, 900);        /* 15 min at 2.00 U/h: 10 pulses */
    uint16_t lost = (uint16_t)(before_temp - p.status.reservoir);
    CHECK(lost == 10);
    send(&p, MEDTRUM_CMD_CANCEL_TEMP_BASAL, NULL, 0);

    CHECK(medtrum_log_newest(&p) == 3);
    CHECK(p.status.storage_sequence == 3);
    send(&p, MEDTRUM_CMD_CANCEL_TEMP_BASAL, NULL, 0); /* none running: writes nothing */
    CHECK(medtrum_log_newest(&p) == 3);
    medtrum_packet_t r = read_record(&p, 2, PATCH);
    check_basal(&r, MEDTRUM_BASAL_STANDARD, MEDTRUM_END_SUCCESS, T0, T0 + 1800, 20, 10);
    r = read_record(&p, 3, PATCH);
    check_basal(&r, MEDTRUM_BASAL_ABSOLUTE_TEMP, MEDTRUM_END_SUCCESS, T0 + 1800, T0 + 2700, 40, lost);
}

/* 3: a temp basal that runs out is written by the tick, dated at its end. */
static void test_temp_expires(void)
{
    medtrum_patch_t p;
    activated(&p);
    set_temp(&p, 60, 10); /* 3.00 U/h for 10 minutes: 10 pulses */
    pass(&p, 595);
    CHECK(medtrum_log_newest(&p) == 2); /* still running */
    pass(&p, 60);
    CHECK(medtrum_log_newest(&p) == 3);
    medtrum_packet_t r = read_record(&p, 3, PATCH);
    check_basal(&r, MEDTRUM_BASAL_ABSOLUTE_TEMP, MEDTRUM_END_SUCCESS, T0, T0 + 600, 60, 10);
    /* The schedule took over at its end. */
    CHECK(p.delivery.seg_open && p.delivery.seg_type == MEDTRUM_BASAL_STANDARD);
    CHECK(p.delivery.seg_start == T0 + 600);
}

/* 4: a temp basal replaced by another ends at the second one's start. */
static void test_temp_replaced(void)
{
    medtrum_patch_t p;
    activated(&p);
    pass(&p, 60);
    set_temp(&p, 40, 30);
    pass(&p, 300);
    set_temp(&p, 10, 30);
    CHECK(medtrum_log_newest(&p) == 3);
    medtrum_packet_t r = read_record(&p, 3, PATCH);
    CHECK(rd32(r.data + D) == T0 + 60);
    CHECK(rd32(r.data + D + 4) == T0 + 360);
    CHECK(r.data[D + 8] == MEDTRUM_BASAL_ABSOLUTE_TEMP);
    CHECK(r.data[D + 9] == MEDTRUM_END_SUCCESS);
    CHECK(rd16(r.data + D + 10) == 40);
}

static void check_bolus(const medtrum_packet_t *r, uint8_t cause, uint32_t start, uint16_t requested,
                        uint16_t delivered)
{
    CHECK(r->response_code == MEDTRUM_RESPONSE_OK);
    CHECK(r->len == 6 + 12 + 28 + 5);
    if (r->len < D + 28) {
        return;
    }
    const uint8_t *d = r->data + D;
    CHECK(r->data[8] == MEDTRUM_REC_BOLUS);
    CHECK((d[0] & 0x0F) == 1); /* normal */
    CHECK(d[1] == cause);
    CHECK(rd32(d + 4) == start);
    CHECK(rd16(d + 8) == requested);
    CHECK(rd16(d + 10) == delivered);
}

/* 5: a bolus is written when it ends: one that completes (cause 0), and one
 * cancelled partway (cause 32, delivered less than requested). */
static void test_bolus(void)
{
    medtrum_patch_t p;
    activated(&p);
    set_bolus(&p, 20); /* 1.00 U: 40 s */
    CHECK(medtrum_log_newest(&p) == 1); /* not at its start */
    pass(&p, 60);
    CHECK(medtrum_log_newest(&p) == 2);
    medtrum_packet_t r = read_record(&p, 2, PATCH);
    check_bolus(&r, MEDTRUM_BOLUS_CAUSE_DONE, T0, 20, 20);

    set_bolus(&p, 40); /* 2.00 U */
    pass(&p, 20);      /* 10 pulses */
    send(&p, MEDTRUM_CMD_CANCEL_BOLUS, (uint8_t[]){1}, 1);
    CHECK(medtrum_log_newest(&p) == 3);
    r = read_record(&p, 3, PATCH);
    check_bolus(&r, MEDTRUM_BOLUS_CAUSE_STOPPED, T0 + 60, 40, 10);
}

/* 6: suspend then resume, as on the bench: the segment ends with reason 6 and
 * an alarm (code 4) follows at the same time; a type-8 record (code 1) at the
 * resume. Nothing covers the suspended stretch. */
static void test_suspend_resume(void)
{
    medtrum_patch_t p;
    activated(&p);
    pass(&p, 600);
    send(&p, MEDTRUM_CMD_SUSPEND_PUMP, (uint8_t[]){3, 30}, 2);
    pass(&p, 1800);
    send(&p, MEDTRUM_CMD_RESUME_PUMP, NULL, 0);
    CHECK(medtrum_log_newest(&p) == 4);

    medtrum_packet_t r = read_record(&p, 2, PATCH);
    check_basal(&r, MEDTRUM_BASAL_STANDARD, MEDTRUM_END_SUSPEND_MANUAL, T0, T0 + 600, 20, 3);

    r = read_record(&p, 3, PATCH);
    CHECK(r.len == 6 + 12 + 16 + 5);
    CHECK(r.data[8] == MEDTRUM_REC_ALARM);
    CHECK(rd32(r.data + D) == 600); /* near the patch age */
    CHECK(rd32(r.data + D + 4) == T0 + 600);
    CHECK(rd16(r.data + D + 8) == MEDTRUM_ALARM_CODE_SUSPENDED);
    CHECK(rd16(r.data + D + 10) == 0xFFFF && rd16(r.data + D + 12) == 5 && rd16(r.data + D + 14) == 34);

    r = read_record(&p, 4, PATCH);
    CHECK(r.len == 6 + 12 + 8 + 5);
    CHECK(r.data[8] == MEDTRUM_REC_AUTO3);
    CHECK(rd16(r.data + D) == MEDTRUM_AUTO3_CODE_RESUMED);
    CHECK(rd16(r.data + D + 2) == 0xFFFF);
    CHECK(rd32(r.data + D + 4) == T0 + 2400);

    /* A new scheduled segment from the resume. */
    CHECK(p.delivery.seg_open && p.delivery.seg_start == T0 + 2400);
}

/* 7: reading changes nothing. Two reads of a record are the same bytes; no
 * record appears because of a read; a record the log does not hold gets the
 * no-record code; each read is listed once for the panel. */
static void test_read_is_pure(void)
{
    medtrum_patch_t p;
    activated(&p);
    set_temp(&p, 40, 30);
    uint16_t newest = medtrum_log_newest(&p);

    medtrum_packet_t a = read_record(&p, 2, PATCH);
    medtrum_packet_t b = read_record(&p, 2, PATCH);
    CHECK_BYTES(a.data + 6, a.len - 6, b.data + 6, b.len - 6);
    CHECK(medtrum_log_newest(&p) == newest);
    CHECK(p.status.storage_sequence == newest);

    medtrum_packet_t none = read_record(&p, 0, PATCH);
    CHECK(none.response_code == MEDTRUM_RESPONSE_NO_RECORD && none.len == 6);
    none = read_record(&p, (uint16_t)(newest + 1), PATCH);
    CHECK(none.response_code == MEDTRUM_RESPONSE_NO_RECORD);
    none = read_record(&p, 1, 0x4321); /* another patch's id */
    CHECK(none.response_code == MEDTRUM_RESPONSE_NO_RECORD);
    CHECK(medtrum_log_newest(&p) == newest);

    CHECK(p.reads.total == 5);
    const medtrum_read_t *last = medtrum_reads_get(&p, 0);
    CHECK(last && last->index == 1 && last->patch_id == 0x4321 &&
          last->response_code == MEDTRUM_RESPONSE_NO_RECORD && last->type == 0);
    const medtrum_read_t *first = medtrum_reads_get(&p, 4);
    CHECK(first && first->index == 2 && first->response_code == MEDTRUM_RESPONSE_OK &&
          first->type == MEDTRUM_REC_BASAL);
    CHECK(medtrum_reads_get(&p, 5) == NULL);
}

/* 8: a new patch's log starts at #1; the old patch's records are gone. */
static void test_new_patch(void)
{
    medtrum_patch_t p;
    activated(&p);
    set_temp(&p, 40, 30);
    send(&p, MEDTRUM_CMD_STOP_PATCH, NULL, 0);
    CHECK(medtrum_log_newest(&p) == 0); /* no patch: its id is cleared */

    medtrum_patch_set_patch_id(&p, (uint8_t[]){0x78, 0x56, 0, 0});
    set_time(&p, T0 + 5000);
    CHECK(medtrum_log_newest(&p) == 1);
    medtrum_packet_t r = read_record(&p, 1, 0x5678);
    CHECK(r.response_code == MEDTRUM_RESPONSE_OK && r.data[8] == MEDTRUM_REC_TIME_SYNC);
    CHECK(rd16(r.data + 14) == 0x5678 && rd16(r.data + 16) == 1);
    r = read_record(&p, 2, PATCH);
    CHECK(r.response_code == MEDTRUM_RESPONSE_NO_RECORD);
}

/* The stop's own records come before the id is cleared: the bolus it cut
 * short, then the running segment with the stop reason. */
static void test_stop(void)
{
    medtrum_patch_t p;
    activated(&p);
    pass(&p, 100);
    set_bolus(&p, 40);
    pass(&p, 20);
    medtrum_packet_t stop = send(&p, MEDTRUM_CMD_STOP_PATCH, NULL, 0);
    CHECK(stop.len >= 10 && rd16(stop.data + 6) == 3); /* the newest record */
    CHECK(p.log.count == 3);
    /* The id is cleared, so the lookup refuses: read the ring itself. */
    const medtrum_rec_t *bolus = &p.log.small[1];
    CHECK(bolus && bolus->type == MEDTRUM_REC_BOLUS && bolus->b == MEDTRUM_BOLUS_CAUSE_STOPPED && bolus->v1 == 10);
    const medtrum_rec_t *seg = &p.log.small[2];
    CHECK(seg && seg->type == MEDTRUM_REC_BASAL && seg->b == MEDTRUM_END_STOP && seg->t1 == T0 + 120);
}

/* 9: the byte layout: the envelope, and the 5 trailing bytes. */
static void test_layout(void)
{
    medtrum_patch_t p;
    activated(&p);
    set_bolus(&p, 20);
    pass(&p, 60);
    medtrum_packet_t r = read_record(&p, 2, PATCH);
    CHECK(r.len == 6 + 45);
    if (r.len < 6 + 45) {
        return;
    }
    const uint8_t *rec = r.data + 6;
    CHECK(rec[0] == 0xAA);
    CHECK(rec[2] == MEDTRUM_REC_BOLUS);
    CHECK(memcmp(rec + 4, p.sn, 4) == 0);
    CHECK(rd16(rec + 8) == PATCH);
    CHECK(rd16(rec + 10) == 2);
    static const uint8_t zeros[16] = {0};
    CHECK(memcmp(rec + 12 + 12, zeros, 16) == 0); /* no extended part */
    CHECK(memcmp(rec + 12 + 28, zeros, 5) == 0);  /* the trailing bytes */
}

/* Every clock set is a time sync, even one that leaves the clock where it
 * was, and a running segment's start moves with the clock. */
static void test_clock_sets(void)
{
    medtrum_patch_t p;
    activated(&p);
    pass(&p, 100);
    set_time(&p, T0 + 100 + 3600); /* an hour forward */
    CHECK(medtrum_log_newest(&p) == 2);
    CHECK(p.delivery.seg_start == T0 + 3600);
    set_time(&p, p.delivery.patch_time); /* no change: still logged */
    CHECK(medtrum_log_newest(&p) == 3);
    medtrum_packet_t r = read_record(&p, 3, PATCH);
    CHECK(r.data[8] == MEDTRUM_REC_TIME_SYNC);
    CHECK(rd32(r.data + D) == rd32(r.data + D + 4));

    uint8_t tz[] = {0x3C, 0x00, 0, 0, 0, 0};
    uint32_t t = T0 + 9000;
    tz[2] = (uint8_t)t, tz[3] = (uint8_t)(t >> 8), tz[4] = (uint8_t)(t >> 16), tz[5] = (uint8_t)(t >> 24);
    send(&p, MEDTRUM_CMD_SET_TIME_ZONE, tz, sizeof tz);
    CHECK(medtrum_log_newest(&p) == 4);

    set_temp(&p, 40, 30);
    r = read_record(&p, 5, PATCH);
    CHECK(rd32(r.data + D) == T0 + 3600 + (9000 - 3700)); /* moved with both sets */
    CHECK(rd32(r.data + D + 4) == T0 + 9000);
}

/* A halt set from the panel ends the segment with that state's reason, and
 * clearing it starts a new one. */
static void test_panel_halt(void)
{
    medtrum_patch_t p;
    activated(&p);
    pass(&p, 300);
    medtrum_patch_set_fault(&p, MEDTRUM_STATE_OCCLUSION);
    CHECK(medtrum_log_newest(&p) == 2);
    medtrum_packet_t r = read_record(&p, 2, PATCH);
    CHECK(r.data[D + 9] == MEDTRUM_END_OCCLUSION);
    CHECK(rd32(r.data + D + 4) == T0 + 300);
    pass(&p, 100);
    medtrum_patch_set_fault(&p, MEDTRUM_STATE_ACTIVE);
    CHECK(p.delivery.seg_open && p.delivery.seg_start == T0 + 400);

    medtrum_patch_set_state(&p, MEDTRUM_STATE_HOURLY_MAX_SUSPENDED);
    r = read_record(&p, 3, PATCH);
    CHECK(r.data[D + 9] == MEDTRUM_END_HOURLY_MAX);
    send(&p, MEDTRUM_CMD_CLEAR_ALARM, (uint8_t[]){MEDTRUM_ALERT_HOURLY, 0}, 2);
    CHECK(p.status.state == MEDTRUM_STATE_ACTIVE);
    CHECK(p.delivery.seg_open);
    CHECK(medtrum_log_newest(&p) == 3); /* no record for leaving the halt */
}

/* The ring keeps the newest records; a wrapped-away one answers no-record.
 * Both sizes: the small built-in log, and storage the platform attaches. */
static void check_wrap(medtrum_patch_t *p, uint16_t cap)
{
    CHECK(medtrum_log_capacity(p) == cap);
    for (int i = 0; i < cap + 5; i++) {
        set_time(p, T0 + (uint32_t)i);
    }
    uint16_t newest = (uint16_t)(cap + 6); /* + #1 from the activation */
    CHECK(medtrum_log_newest(p) == newest);
    CHECK(medtrum_log_oldest(p) == 7);
    CHECK(p->status.storage_sequence == newest);
    CHECK(read_record(p, 6, PATCH).response_code == MEDTRUM_RESPONSE_NO_RECORD);
    medtrum_packet_t r = read_record(p, 7, PATCH);
    CHECK(r.response_code == MEDTRUM_RESPONSE_OK && rd16(r.data + 16) == 7);
    r = read_record(p, newest, PATCH);
    CHECK(r.response_code == MEDTRUM_RESPONSE_OK && rd32(r.data + D + 4) == T0 + cap + 4);
}

static void test_wrap(void)
{
    medtrum_patch_t p;
    activated(&p);
    check_wrap(&p, MEDTRUM_LOG_SMALL);

    static medtrum_rec_t storage[MEDTRUM_LOG_CAP];
    activated(&p);
    medtrum_log_attach(&p, storage, MEDTRUM_LOG_CAP);
    set_time(&p, T0); /* #1 again: attaching empties the log */
    check_wrap(&p, MEDTRUM_LOG_CAP);
}

/* A saved tail longer than a small log keeps its newest records. */
static void test_restore_small(void)
{
    medtrum_patch_t p;
    activated(&p);
    medtrum_rec_t saved[MEDTRUM_LOG_SMALL + 10];
    for (int i = 0; i < MEDTRUM_LOG_SMALL + 10; i++) {
        saved[i] = (medtrum_rec_t){.type = MEDTRUM_REC_TIME_SYNC, .t0 = (uint32_t)i, .t1 = (uint32_t)i};
    }
    medtrum_log_restore(&p, PATCH, 100, saved, MEDTRUM_LOG_SMALL + 10);
    CHECK(medtrum_log_oldest(&p) == 110);
    CHECK(medtrum_log_newest(&p) == 100 + MEDTRUM_LOG_SMALL + 9);
    const medtrum_rec_t *r = medtrum_log_get(&p, 110);
    CHECK(r && r->t0 == 10);
}

/* A saved tail restores the newest records under their own sequences. */
static void test_restore(void)
{
    medtrum_patch_t p;
    activated(&p);
    set_temp(&p, 40, 30);
    set_bolus(&p, 4);
    pass(&p, 20);
    send(&p, MEDTRUM_CMD_CANCEL_TEMP_BASAL, NULL, 0);
    /* #1 time sync, #2 the schedule the temp interrupted, #3 the bolus, #4 the temp. */
    if (medtrum_log_newest(&p) != 4) {
        CHECK(medtrum_log_newest(&p) == 4);
        return;
    }
    medtrum_rec_t tail[2] = {*medtrum_log_get(&p, 3), *medtrum_log_get(&p, 4)};
    medtrum_packet_t want = read_record(&p, 4, PATCH);

    medtrum_patch_t q;
    medtrum_patch_init(&q, p.sn);
    q.delivery = p.delivery;
    q.status = p.status;
    medtrum_log_restore(&q, PATCH, 3, tail, 2);
    CHECK(medtrum_log_newest(&q) == 4 && medtrum_log_oldest(&q) == 3);
    CHECK(read_record(&q, 2, PATCH).response_code == MEDTRUM_RESPONSE_NO_RECORD);
    medtrum_packet_t got = read_record(&q, 4, PATCH);
    CHECK_BYTES(got.data + 6, got.len - 6, want.data + 6, want.len - 6);
}

int main(void)
{
    test_activation();
    test_temp_cancelled();
    test_temp_expires();
    test_temp_replaced();
    test_bolus();
    test_suspend_resume();
    test_read_is_pure();
    test_new_patch();
    test_stop();
    test_layout();
    test_clock_sets();
    test_panel_halt();
    test_wrap();
    test_restore();
    test_restore_small();

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
