/*
 * Pairing, as a Tandem pump with API 3.2 or later does it: EC-JPAKE keyed on
 * the six digits it shows, in five requests on the AUTHORIZATION
 * characteristic. Round 1 comes in two halves (Jpake1a, Jpake1b), then round
 * 2 (Jpake2); the last two (Jpake3SessionKey, Jpake4KeyConfirmation) make and
 * confirm a session key from the secret and a nonce of the pump's. A phone
 * that paired before sends only those two, against the secret both kept.
 * Follows faketandem's pkg/handler/jpake_auth.go and jpake_quickreconnect.go.
 *
 * Not here: the 16-character challenge of older t:slim X2 firmware
 * (CentralChallenge, PumpChallenge).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <string.h>

#include "tandem_internal.h"

void td_session_key(const uint8_t nonce[8], const uint8_t secret[TD_JPAKE_SECRET], uint8_t out[32])
{
    uint8_t prk[32];
    const uint8_t one = 0x01;
    td_hmac_sha256(nonce, 8, secret, TD_JPAKE_SECRET, prk);
    td_hmac_sha256(prk, sizeof prk, &one, 1, out);
}

void td_pairing_reset(tandem_t *p)
{
    td_jpake_free(p->jpake);
    p->jpake = NULL;
    p->jpake_step = TD_JPAKE_IDLE;
    p->jpake_quick = false;
    p->jpake_round2_failed = false;
    memset(p->jpake_secret, 0, sizeof p->jpake_secret);
}

/* No later round can save an exchange that failed: the link is dropped, and
 * the phone pairs again from the start. */
static void failed(tandem_t *p, const char *why)
{
    td_pairing_reset(p);
    td_drop_link(p, why);
}

/* The requests of rounds 1 and 2: an app instance id, then the round's bytes. */
static const uint8_t *challenge(const td_request_t *rq, size_t want)
{
    return rq->len == 2 + want ? rq->cargo + 2 : NULL;
}

static void reply_round(tandem_t *p, const td_request_t *rq, td_msg_t response, const uint8_t *round, size_t n)
{
    uint8_t cargo[2 + TD_JPAKE_ROUND2_SERVER] = {0}; /* app instance id 0 */
    memcpy(cargo + 2, round, n);
    td_reply(p, rq, response, cargo, 2 + n);
}

static void io_random(void *ctx, uint8_t *out, size_t n)
{
    tandem_t *p = ctx;
    p->io->random(p->io->ctx, out, n);
}

static void jpake_1a(tandem_t *p, const td_request_t *rq)
{
    const uint8_t *half = challenge(rq, TD_JPAKE_HALF);
    if (!half || p->jpake_step != TD_JPAKE_IDLE) {
        failed(p, "Jpake1aRequest out of turn");
        return;
    }
    p->jpake = td_jpake_new(true, (const uint8_t *)p->st.pairing_code, strlen(p->st.pairing_code), io_random, p);
    if (!p->jpake || !td_jpake_write_round1(p->jpake, p->jpake_server1)) {
        failed(p, "could not make round 1");
        return;
    }
    memcpy(p->jpake_client1, half, TD_JPAKE_HALF);
    p->jpake_step = TD_JPAKE_AWAIT_1B;
    reply_round(p, rq, TD_JPAKE1A_RESPONSE, p->jpake_server1, TD_JPAKE_HALF);
}

static void jpake_1b(tandem_t *p, const td_request_t *rq)
{
    const uint8_t *half = challenge(rq, TD_JPAKE_HALF);
    if (!half || p->jpake_step != TD_JPAKE_AWAIT_1B) {
        failed(p, "Jpake1bRequest out of turn");
        return;
    }
    memcpy(p->jpake_client1 + TD_JPAKE_HALF, half, TD_JPAKE_HALF);
    if (!td_jpake_read_round1(p->jpake, p->jpake_client1)) {
        failed(p, "the phone's round 1 did not verify");
        return;
    }
    p->jpake_step = TD_JPAKE_AWAIT_2;
    reply_round(p, rq, TD_JPAKE1B_RESPONSE, p->jpake_server1 + TD_JPAKE_HALF, TD_JPAKE_HALF);
}

static void jpake_2(tandem_t *p, const td_request_t *rq)
{
    const uint8_t *round2 = challenge(rq, TD_JPAKE_ROUND2_CLIENT);
    if (p->jpake_step != TD_JPAKE_AWAIT_2) {
        failed(p, "Jpake2Request out of turn");
        return;
    }
    uint8_t mine[TD_JPAKE_ROUND2_SERVER];
    size_t len = 0;
    if (!td_jpake_write_round2(p->jpake, mine, sizeof mine, &len)) {
        failed(p, "could not make round 2");
        return;
    }
    /* A round 2 that does not verify is answered all the same and fails the
     * exchange at the next request, as pumpX2's own server does. */
    p->jpake_round2_failed = !round2 || !td_jpake_read_round2(p->jpake, round2, TD_JPAKE_ROUND2_CLIENT) ||
                             !td_jpake_secret(p->jpake, p->jpake_secret);
    p->jpake_step = TD_JPAKE_AWAIT_3;
    reply_round(p, rq, TD_JPAKE2_RESPONSE, mine, len);
}

static void jpake_3(tandem_t *p, const td_request_t *rq)
{
    if (p->jpake_step == TD_JPAKE_IDLE) {
        /* A phone that paired before: straight to the session key, from the
         * secret of that pairing. Without one it has to pair in full. */
        if (!p->st.paired) {
            failed(p, "the phone reconnected with a pairing the pump does not have");
            return;
        }
        memcpy(p->jpake_secret, p->st.long_term_key, TD_JPAKE_SECRET);
        p->jpake_quick = true;
    } else if (p->jpake_step != TD_JPAKE_AWAIT_3 || p->jpake_round2_failed) {
        failed(p, p->jpake_round2_failed ? "the phone's round 2 did not verify (a wrong pairing code?)"
                                         : "Jpake3SessionKeyRequest out of turn");
        return;
    }
    p->io->random(p->io->ctx, p->jpake_nonce3, sizeof p->jpake_nonce3);
    p->jpake_step = TD_JPAKE_AWAIT_4;
    td_jpake3_session_key_response_t m = {0};
    memcpy(m.device_key_nonce, p->jpake_nonce3, sizeof m.device_key_nonce);
    uint8_t cargo[TD_SIZE_JPAKE3_SESSION_KEY_RESPONSE];
    td_reply(p, rq, TD_JPAKE3_SESSION_KEY_RESPONSE, cargo, td_jpake3_session_key_response_encode(&m, cargo));
}

static bool same(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t diff = 0;
    for (size_t i = 0; i < n; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0;
}

/* Jpake4KeyConfirmation, either way: app instance id, a nonce, 8 reserved
 * bytes, and HMAC-SHA256 of the nonce under the session key. */
#define KC_NONCE 2
#define KC_DIGEST 18

static void jpake_4(tandem_t *p, const td_request_t *rq)
{
    if (p->jpake_step != TD_JPAKE_AWAIT_4 || rq->len != TD_SIZE_JPAKE4_KEY_CONFIRMATION_REQUEST) {
        failed(p, "Jpake4KeyConfirmationRequest out of turn");
        return;
    }
    uint8_t key[32], digest[32];
    td_session_key(p->jpake_nonce3, p->jpake_secret, key);
    td_hmac_sha256(key, sizeof key, rq->cargo + KC_NONCE, 8, digest);
    if (!same(digest, rq->cargo + KC_DIGEST, sizeof digest)) {
        failed(p, p->jpake_quick ? "the phone's key confirmation did not verify: its pairing is not this pump's"
                                 : "the phone's key confirmation did not verify (a wrong pairing code?)");
        return;
    }
    uint8_t cargo[TD_SIZE_JPAKE4_KEY_CONFIRMATION_RESPONSE] = {0};
    p->io->random(p->io->ctx, cargo + KC_NONCE, 8);
    td_hmac_sha256(key, sizeof key, cargo + KC_NONCE, 8, cargo + KC_DIGEST);
    td_reply(p, rq, TD_JPAKE4_KEY_CONFIRMATION_RESPONSE, cargo, sizeof cargo);

    /* The session's messages are signed with the key both sides just proved
     * they hold, and the secret is kept for the phone's next connection. */
    if (!p->jpake_quick) {
        memcpy(p->st.long_term_key, p->jpake_secret, TD_JPAKE_SECRET);
        p->st.paired = true;
        p->dirty = true;
    }
    td_log(p, "paired%s", p->jpake_quick ? " again, from the kept secret" : "");
    td_pairing_reset(p);
    tandem_set_authenticated(p, key, sizeof key);
}

/* The 16-character challenge of older firmware is not here: its requests
 * go unanswered. */
static void legacy_challenge(tandem_t *p, const td_request_t *rq)
{
    td_log(p, "%s: this pump pairs by its six digits only", td_msg_table[rq->id].name);
}

const td_handler_t td_handlers_pairing[] = {
    {TD_CENTRAL_CHALLENGE_REQUEST, false, legacy_challenge},
    {TD_PUMP_CHALLENGE_REQUEST, false, legacy_challenge},
    {TD_JPAKE1A_REQUEST, false, jpake_1a},
    {TD_JPAKE1B_REQUEST, false, jpake_1b},
    {TD_JPAKE2_REQUEST, false, jpake_2},
    {TD_JPAKE3_SESSION_KEY_REQUEST, false, jpake_3},
    {TD_JPAKE4_KEY_CONFIRMATION_REQUEST, false, jpake_4},
    {TD_MSG_COUNT, false, NULL},
};
