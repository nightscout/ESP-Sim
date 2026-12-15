/*
 * A recorded CareSens Air session to replay: what the simulated Air sends in
 * place of its synthetic values (its sensor info, the C0 02 start values and
 * each record's raw values), so that an app's own calculation can be checked
 * against known results.
 *
 * The file is made outside this repository and built into the firmware only
 * when the build is pointed at it (AIR_REPLAY_DIR, see the README): no
 * session data is kept here. This is only its loader.
 *
 * Format, little-endian, packed:
 *   "AIRRPL1\0" (8), u32 count, u32 start (Unix seconds), f32 vref, f32 eapp,
 *   u16 info_len, info_len bytes of sensor info (sent first in the C2 info),
 *   then count records of 70 bytes:
 *   u32 seq (1, 2, ...), u32 time (Unix seconds), u16 temperature (x100),
 *   30 x u16 raw values.
 *
 * "AIRRPL2\0" is the same, followed by count entries of 6 bytes: what an
 * app's calculation should show for each record, worked out where the file
 * was made (the panel shows it, so a bench run can be checked against it):
 *   u8 kind (AIR_EXP_*), u16 mg/dL (kind NUMBER) or the sensor's code (kind
 *   STATE), i8 trend (0x7F none), u8 calibration (AIR_CAL_*), u8 0.
 *
 * TEST EQUIPMENT ONLY. SPDX-License-Identifier: GPL-3.0-or-later
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AIR_REPLAY_MAGIC "AIRRPL1"
#define AIR_REPLAY_MAGIC2 "AIRRPL2"
#define AIR_REPLAY_EXPECTED 6 /* bytes per record, AIRRPL2 only */
#define AIR_REPLAY_HEADER 26 /* magic, count, start, vref, eapp, info_len */
#define AIR_REPLAY_RECORD 70
#define AIR_REPLAY_INFO_MAX 724 /* the C2 info's body */

typedef struct {
    const uint8_t *data;
    size_t len;
    uint32_t count;
    uint32_t start;
    float vref, eapp;
    uint16_t info_len;
    const uint8_t *info;
    const uint8_t *records;
    const uint8_t *expected; /* AIRRPL2's expected outputs, or NULL */
} air_replay_t;

#define AIR_EXP_NONE 0
#define AIR_EXP_NUMBER 1
#define AIR_EXP_BELOW 2
#define AIR_EXP_ABOVE 3
#define AIR_EXP_STATE 4

#define AIR_CAL_UNKNOWN 0
#define AIR_CAL_ALLOWED 1
#define AIR_CAL_NOT_STEADY 2
#define AIR_CAL_WARM_UP 3
#define AIR_CAL_NO_READING 4

typedef struct {
    uint8_t kind;    /* AIR_EXP_* */
    uint16_t value;  /* mg/dL, or the sensor's code */
    int8_t trend;    /* 0x7F none */
    uint8_t cal;     /* AIR_CAL_* */
} air_replay_exp_t;

typedef struct {
    uint32_t seq;
    uint32_t t;        /* Unix seconds in the recording */
    uint16_t temp_c100;
    uint16_t adc[30];
} air_replay_rec_t;

/* Checks the file and points r into it (it is not copied). False: not a
 * replay file, or its sizes do not add up. */
bool air_replay_open(air_replay_t *r, const uint8_t *data, size_t len);
/* Record k (1..count); false past the end. */
bool air_replay_record(const air_replay_t *r, uint32_t k, air_replay_rec_t *out);
/* What an app should show for record k (AIRRPL2 only); false otherwise. */
bool air_replay_expected(const air_replay_t *r, uint32_t k, air_replay_exp_t *out);
/* Words for AIR_CAL_*. */
const char *air_cal_name(uint8_t cal);
