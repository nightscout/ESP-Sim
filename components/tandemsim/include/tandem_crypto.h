/*
 * The crypto the simulated Tandem pump needs from its platform: HMAC, and the
 * EC-JPAKE exchange (mbed TLS's, on P-256 with SHA-256, as the pump runs it).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void td_hmac_sha1(const uint8_t *key, size_t key_len, const uint8_t *p, size_t n, uint8_t out[20]);
void td_hmac_sha256(const uint8_t *key, size_t key_len, const uint8_t *p, size_t n, uint8_t out[32]);

#define TD_JPAKE_ROUND1 330 /* two key shares with their proofs */
#define TD_JPAKE_HALF 165
#define TD_JPAKE_ROUND2_SERVER 168 /* the curve's 3 bytes, then a key share and proof */
#define TD_JPAKE_ROUND2_CLIENT 165
#define TD_JPAKE_SECRET 32

typedef void (*td_random_fn)(void *ctx, uint8_t *out, size_t n);

/* One side of an exchange. The pump is the server; the tests' phone is the client. */
typedef struct td_jpake td_jpake_t;

td_jpake_t *td_jpake_new(bool server, const uint8_t *secret, size_t secret_len, td_random_fn random, void *random_ctx);
void td_jpake_free(td_jpake_t *j);
bool td_jpake_write_round1(td_jpake_t *j, uint8_t out[TD_JPAKE_ROUND1]);
bool td_jpake_read_round1(td_jpake_t *j, const uint8_t in[TD_JPAKE_ROUND1]);
/* The server's round 2 is TD_JPAKE_ROUND2_SERVER bytes, the client's TD_JPAKE_ROUND2_CLIENT. */
bool td_jpake_write_round2(td_jpake_t *j, uint8_t *out, size_t cap, size_t *len);
bool td_jpake_read_round2(td_jpake_t *j, const uint8_t *in, size_t n);
bool td_jpake_secret(td_jpake_t *j, uint8_t out[TD_JPAKE_SECRET]);
