/* The Tandem pump's crypto, from mbed TLS: see tandem_crypto.h.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdlib.h>

#include "mbedtls/ecjpake.h"
#include "mbedtls/md.h"

#include "tandem_crypto.h"

static void hmac(mbedtls_md_type_t type, const uint8_t *key, size_t key_len, const uint8_t *p, size_t n, uint8_t *out)
{
    mbedtls_md_hmac(mbedtls_md_info_from_type(type), key, key_len, p, n, out);
}

void td_hmac_sha1(const uint8_t *key, size_t key_len, const uint8_t *p, size_t n, uint8_t out[20])
{
    hmac(MBEDTLS_MD_SHA1, key, key_len, p, n, out);
}

void td_hmac_sha256(const uint8_t *key, size_t key_len, const uint8_t *p, size_t n, uint8_t out[32])
{
    hmac(MBEDTLS_MD_SHA256, key, key_len, p, n, out);
}

struct td_jpake {
    mbedtls_ecjpake_context ctx;
    td_random_fn random;
    void *random_ctx;
    bool server;
};

static int rng(void *arg, unsigned char *out, size_t n)
{
    td_jpake_t *j = arg;
    j->random(j->random_ctx, out, n);
    return 0;
}

td_jpake_t *td_jpake_new(bool server, const uint8_t *secret, size_t secret_len, td_random_fn random, void *random_ctx)
{
    td_jpake_t *j = calloc(1, sizeof *j);
    if (!j) {
        return NULL;
    }
    j->random = random;
    j->random_ctx = random_ctx;
    j->server = server;
    mbedtls_ecjpake_init(&j->ctx);
    if (mbedtls_ecjpake_setup(&j->ctx, server ? MBEDTLS_ECJPAKE_SERVER : MBEDTLS_ECJPAKE_CLIENT, MBEDTLS_MD_SHA256,
                              MBEDTLS_ECP_DP_SECP256R1, secret, secret_len) != 0) {
        td_jpake_free(j);
        return NULL;
    }
    return j;
}

void td_jpake_free(td_jpake_t *j)
{
    if (j) {
        mbedtls_ecjpake_free(&j->ctx);
        free(j);
    }
}

/* mbed TLS writes a proof's number in as few bytes as it takes, so about one
 * message in a hundred comes out a byte short of the fixed length the pump's
 * messages carry. Writing again draws new random values. */
#define JPAKE_TRIES 16

bool td_jpake_write_round1(td_jpake_t *j, uint8_t out[TD_JPAKE_ROUND1])
{
    for (int i = 0; i < JPAKE_TRIES; i++) {
        size_t len = 0;
        if (mbedtls_ecjpake_write_round_one(&j->ctx, out, TD_JPAKE_ROUND1, &len, rng, j) != 0) {
            return false;
        }
        if (len == TD_JPAKE_ROUND1) {
            return true;
        }
    }
    return false;
}

bool td_jpake_read_round1(td_jpake_t *j, const uint8_t in[TD_JPAKE_ROUND1])
{
    return mbedtls_ecjpake_read_round_one(&j->ctx, in, TD_JPAKE_ROUND1) == 0;
}

bool td_jpake_write_round2(td_jpake_t *j, uint8_t *out, size_t cap, size_t *len)
{
    size_t want = j->server ? TD_JPAKE_ROUND2_SERVER : TD_JPAKE_ROUND2_CLIENT;
    if (cap < want) {
        return false;
    }
    for (int i = 0; i < JPAKE_TRIES; i++) {
        if (mbedtls_ecjpake_write_round_two(&j->ctx, out, cap, len, rng, j) != 0) {
            return false;
        }
        if (*len == want) {
            return true;
        }
    }
    return false;
}

bool td_jpake_read_round2(td_jpake_t *j, const uint8_t *in, size_t n)
{
    return mbedtls_ecjpake_read_round_two(&j->ctx, in, n) == 0;
}

bool td_jpake_secret(td_jpake_t *j, uint8_t out[TD_JPAKE_SECRET])
{
    size_t len = 0;
    return mbedtls_ecjpake_derive_secret(&j->ctx, out, TD_JPAKE_SECRET, &len, rng, j) == 0 && len == TD_JPAKE_SECRET;
}
