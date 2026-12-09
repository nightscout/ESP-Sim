/*
 * Host tests for the simulated Tandem pump. The message codec and the framing
 * are checked against what faketandem's own Go code gives
 * (tools/tandemgen/gen.sh writes golden_tandem.h and golden_tandem_msgs.inc).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "golden_tandem.h"
#include "tandem.h"
#include "test.h"

int failures, checks;

/* Used by the generated checks only when a message has a float field. */
static inline __attribute__((unused)) uint32_t td_f32_bits(float f)
{
    uint32_t bits;
    memcpy(&bits, &f, sizeof bits);
    return bits;
}

/* ---- the generated codec ---------------------------------------------------- */

static void test_messages_against_faketandem(void)
{
#include "golden_tandem_msgs.inc"
}

static void test_message_table(void)
{
    CHECK(strcmp(td_msg_table[TD_API_VERSION_REQUEST].name, "ApiVersionRequest") == 0);
    CHECK(td_msg_table[TD_API_VERSION_REQUEST].pair == TD_API_VERSION_RESPONSE);
    CHECK(td_msg_table[TD_API_VERSION_RESPONSE].pair == TD_API_VERSION_REQUEST);
    CHECK(td_msg_find(TD_CHR_CURRENT_STATUS, TD_OP_API_VERSION_REQUEST, true) == TD_API_VERSION_REQUEST);
    CHECK(td_msg_find(TD_CHR_CURRENT_STATUS, TD_OP_API_VERSION_RESPONSE, false) == TD_API_VERSION_RESPONSE);
    CHECK(td_msg_find(TD_CHR_CONTROL, TD_OP_INITIATE_BOLUS_REQUEST, true) == TD_INITIATE_BOLUS_REQUEST);
    CHECK(td_msg_table[TD_INITIATE_BOLUS_REQUEST].flags & TD_MSG_SIGNED);
    CHECK(td_msg_table[TD_INITIATE_BOLUS_REQUEST].flags & TD_MSG_MODIFIES_INSULIN);
    CHECK(td_msg_find(TD_CHR_CONTROL, 0x01, true) == TD_MSG_COUNT);
    /* One request to an opcode on a characteristic, so a lookup has one
     * answer. (The control stream has no requests, only pumpX2's stand-ins
     * for them, and its messages share opcodes.) */
    for (int i = 0; i < TD_MSG_COUNT; i++) {
        const td_msg_info_t *m = &td_msg_table[i];
        if ((m->flags & TD_MSG_REQUEST) && m->chr != TD_CHR_CONTROL_STREAM) {
            CHECK(td_msg_find((td_chr_t)m->chr, m->opcode, true) == (td_msg_t)i);
        }
    }
}

/* ---- framing ------------------------------------------------------------------ */

static void test_frames_against_faketandem(void)
{
    for (size_t k = 0; k < sizeof golden_td_frames / sizeof golden_td_frames[0]; k++) {
        const golden_td_frame_t *g = &golden_td_frames[k];
        uint8_t body[TD_BODY_MAX];
        size_t n = td_body_build(g->opcode, g->tx_id, g->cargo, g->cargo_len, g->is_signed ? g->key : NULL, g->key_len,
                                 g->since_reset, body);
        CHECK(n > 0);
        CHECK(td_fragment_count(n, g->chunk) == g->n_frames);

        /* Each fragment, and the message put back together from them. */
        td_reassembly_t r;
        td_reassembly_reset(&r);
        td_message_t msg = {0};
        const uint8_t *want = g->frames;
        int done = 0;
        for (int i = 0; i < g->n_frames; i++) {
            uint8_t frag[TD_FRAGMENT_MAX];
            size_t len = td_fragment(body, n, g->tx_id, g->chunk, i, frag);
            CHECK_BYTES(frag, len, want + 1, want[0]);
            done = td_reassembly_add(&r, want + 1, want[0], &msg);
            CHECK(done == (i == g->n_frames - 1 ? 1 : 0));
            want += 1 + want[0];
        }
        CHECK(want == g->frames + g->frames_len);
        CHECK(td_fragment(body, n, g->tx_id, g->chunk, g->n_frames, body) == 0);
        if (done != 1) {
            continue;
        }
        CHECK(msg.opcode == g->opcode && msg.tx_id == g->tx_id);
        if (g->is_signed) {
            uint32_t since = 0;
            CHECK(td_signature_ok(&msg, g->key, g->key_len, &since));
            CHECK(since == g->since_reset);
            CHECK_BYTES(msg.payload, msg.payload_len - TD_TRAILER, g->cargo, g->cargo_len);
            uint8_t other[4] = {1, 2, 3, 4};
            CHECK(!td_signature_ok(&msg, other, sizeof other, NULL));
        } else {
            CHECK_BYTES(msg.payload, msg.payload_len, g->cargo, g->cargo_len);
        }
    }
}

static void test_reassembly_refuses_damage(void)
{
    uint8_t body[TD_BODY_MAX], frag[TD_FRAGMENT_MAX];
    uint8_t cargo[30] = {1, 2, 3};
    size_t n = td_body_build(0x29, 7, cargo, sizeof cargo, NULL, 0, 0, body);
    td_reassembly_t r;
    td_reassembly_reset(&r);
    td_message_t msg;

    /* A flipped byte: the CRC no longer holds. */
    size_t len = td_fragment(body, n, 7, TD_CHUNK_DEFAULT, 0, frag);
    frag[5] ^= 0x40;
    CHECK(td_reassembly_add(&r, frag, len, &msg) == 0);
    len = td_fragment(body, n, 7, TD_CHUNK_DEFAULT, 1, frag);
    CHECK(td_reassembly_add(&r, frag, len, &msg) == -1);

    /* A message abandoned part-way: the next transaction starts clean. */
    len = td_fragment(body, n, 7, TD_CHUNK_DEFAULT, 0, frag);
    CHECK(td_reassembly_add(&r, frag, len, &msg) == 0);
    size_t n2 = td_body_build(0x20, 8, NULL, 0, NULL, 0, 0, body);
    len = td_fragment(body, n2, 8, TD_CHUNK_DEFAULT, 0, frag);
    CHECK(td_reassembly_add(&r, frag, len, &msg) == 1);
    CHECK(msg.opcode == 0x20 && msg.tx_id == 8 && msg.payload_len == 0);

    /* Too short to be a fragment, and a length byte that disagrees. */
    CHECK(td_reassembly_add(&r, frag, 1, &msg) == -1);
    uint8_t lie[] = {0, 9, 0x20, 9, 5, 0, 0};
    CHECK(td_reassembly_add(&r, lie, sizeof lie, &msg) == -1);

    CHECK(td_chunk_for_mtu(23) == 18);
    CHECK(td_chunk_for_mtu(20) == 18);
    CHECK(td_chunk_for_mtu(185) == 180);
    CHECK(td_chunk_for_mtu(247) == 242);
    /* More than 255 bytes of payload has no length byte. */
    uint8_t big[240] = {0};
    uint8_t key[4] = {1};
    CHECK(td_body_build(1, 1, big, sizeof big, key, sizeof key, 0, body) == 0);
}

/* ---- EC-JPAKE ------------------------------------------------------------------- */

static void counting_random(void *ctx, uint8_t *out, size_t n)
{
    uint32_t *state = ctx;
    for (size_t i = 0; i < n; i++) {
        *state = *state * 1664525u + 1013904223u;
        out[i] = (uint8_t)(*state >> 24);
    }
}

static void test_jpake_agrees_with_itself(void)
{
    /* This seed's first proof would come out a byte short: td_jpake_write_round1 draws again. */
    uint32_t seed_a = 1, seed_b = 2;
    const uint8_t code[] = "123456";
    td_jpake_t *pump = td_jpake_new(true, code, 6, counting_random, &seed_a);
    td_jpake_t *phone = td_jpake_new(false, code, 6, counting_random, &seed_b);
    CHECK(pump && phone);
    uint8_t a1[TD_JPAKE_ROUND1], b1[TD_JPAKE_ROUND1], a2[200], b2[200], ka[32], kb[32];
    size_t a2n = 0, b2n = 0;
    CHECK(td_jpake_write_round1(phone, b1));
    CHECK(td_jpake_write_round1(pump, a1));
    CHECK(td_jpake_read_round1(pump, b1));
    CHECK(td_jpake_read_round1(phone, a1));
    CHECK(td_jpake_write_round2(pump, a2, sizeof a2, &a2n) && a2n == TD_JPAKE_ROUND2_SERVER);
    CHECK(td_jpake_write_round2(phone, b2, sizeof b2, &b2n) && b2n == TD_JPAKE_ROUND2_CLIENT);
    CHECK(td_jpake_read_round2(pump, b2, b2n));
    CHECK(td_jpake_read_round2(phone, a2, a2n));
    CHECK(td_jpake_secret(pump, ka) && td_jpake_secret(phone, kb));
    CHECK(memcmp(ka, kb, 32) == 0);
    td_jpake_free(pump);
    td_jpake_free(phone);

    /* Another code: the proofs still verify, the secrets differ. */
    pump = td_jpake_new(true, code, 6, counting_random, &seed_a);
    phone = td_jpake_new(false, (const uint8_t *)"654321", 6, counting_random, &seed_b);
    CHECK(td_jpake_write_round1(phone, b1) && td_jpake_write_round1(pump, a1));
    CHECK(td_jpake_read_round1(pump, b1) && td_jpake_read_round1(phone, a1));
    CHECK(td_jpake_write_round2(pump, a2, sizeof a2, &a2n) && td_jpake_write_round2(phone, b2, sizeof b2, &b2n));
    CHECK(td_jpake_read_round2(pump, b2, b2n) && td_jpake_read_round2(phone, a2, a2n));
    CHECK(td_jpake_secret(pump, ka) && td_jpake_secret(phone, kb));
    CHECK(memcmp(ka, kb, 32) != 0);
    td_jpake_free(pump);
    td_jpake_free(phone);
}

/* ---- the pump --------------------------------------------------------------------- */

/* A board for the pump: a clock the test sets, numbers from a seed, and what
 * the pump sent, kept in order. */
typedef struct {
    td_chr_t chr;
    uint8_t data[TD_FRAGMENT_MAX];
    size_t len;
} sent_t;

static struct {
    tandem_t pump;
    int64_t now_ms;
    uint32_t seed;
    sent_t sent[1024];
    int n_sent, taken;
    int drops, saves;
    tandem_state_t saved;
} board;

static int64_t board_now(void *ctx)
{
    return board.now_ms;
}

static int32_t board_offset(void *ctx)
{
    return 0;
}

static void board_random(void *ctx, uint8_t *out, size_t n)
{
    counting_random(&board.seed, out, n);
}

static void board_notify(void *ctx, td_chr_t chr, const uint8_t *p, size_t n)
{
    if (board.n_sent < (int)(sizeof board.sent / sizeof board.sent[0])) {
        sent_t *s = &board.sent[board.n_sent++];
        s->chr = chr;
        s->len = n;
        memcpy(s->data, p, n);
    }
}

static void board_disconnect(void *ctx)
{
    board.drops++;
    tandem_on_disconnect(&board.pump);
}

static void board_save(void *ctx, const tandem_state_t *st)
{
    board.saves++;
    board.saved = *st;
}

static const tandem_io_t board_io = {
    .now_ms = board_now,
    .utc_offset = board_offset,
    .random = board_random,
    .notify = board_notify,
    .disconnect = board_disconnect,
    .save = board_save,
};

static void board_start(const tandem_state_t *st)
{
    memset(&board, 0, sizeof board);
    board.now_ms = 1773480413000LL;
    board.seed = 99;
    tandem_state_t fresh;
    if (!st) {
        tandem_state_default(&fresh);
        st = &fresh;
    }
    tandem_init(&board.pump, st, &board_io);
}

static void board_connect(uint16_t mtu)
{
    CHECK(tandem_on_connect(&board.pump, mtu));
    for (int c = 0; c < TD_CHR_COUNT; c++) {
        tandem_on_subscribe(&board.pump, (td_chr_t)c, true);
    }
}

/* What faketandem answered, step for step. */
static void test_sessions_against_faketandem(void)
{
    for (size_t k = 0; k < sizeof golden_td_sessions / sizeof golden_td_sessions[0]; k++) {
        const golden_td_session_t *se = &golden_td_sessions[k];
        board_start(NULL);
        bool started = false;
        for (size_t i = 0; i < se->n; i++) {
            const golden_td_step_t *st = &se->steps[i];
            bool expects = st->kind == 'N' || st->kind == 'X';
            if (!expects) {
                /* Everything the step before made the pump do was expected. */
                if (board.taken != board.n_sent || board.drops) {
                    failures++;
                    fprintf(stderr, "FAIL session %s, before step %zu: the pump did more than faketandem\n", se->name, i);
                }
                board.n_sent = board.taken = board.drops = 0;
            }
            switch (st->kind) {
            case 'T':
                board.now_ms = st->at_ms;
                if (!started) {
                    /* The pump starts at the first clock. */
                    tandem_state_t fresh;
                    tandem_state_default(&fresh);
                    tandem_init(&board.pump, &fresh, &board_io);
                    started = true;
                }
                break;
            case 'R':
                tandem_set_reservoir(&board.pump, (double)st->at_ms / 1000);
                break;
            case 'B':
                tandem_set_battery(&board.pump, st->number);
                break;
            case 'E':
                tandem_raise(&board.pump, (td_note_t)st->chr, (uint8_t)st->number, (uint32_t)st->at_ms);
                break;
            case 'Y':
                tandem_set_basal_cycle(&board.pump, st->number != 0);
                break;
            case 'K':
                tandem_tick(&board.pump);
                break;
            case 'V':
                for (int64_t second = 0; second < st->at_ms; second++) {
                    board.now_ms += 1000;
                    tandem_tick(&board.pump);
                }
                break;
            case 'C':
                CHECK(tandem_on_connect(&board.pump, st->number));
                break;
            case 'S':
                tandem_on_subscribe(&board.pump, (td_chr_t)st->chr, st->number != 0);
                break;
            case 'W':
                tandem_on_write(&board.pump, (td_chr_t)st->chr, st->data, st->len);
                break;
            case 'D':
                tandem_on_disconnect(&board.pump);
                break;
            case 'A':
                tandem_set_authenticated(&board.pump, st->data, st->len);
                break;
            case 'N':
                checks++;
                if (board.taken >= board.n_sent) {
                    failures++;
                    fprintf(stderr, "FAIL session %s, step %zu: the pump sent nothing\n", se->name, i);
                    break;
                }
                CHECK(board.sent[board.taken].chr == (td_chr_t)st->chr);
                CHECK_BYTES(board.sent[board.taken].data, board.sent[board.taken].len, st->data, st->len);
                board.taken++;
                break;
            case 'X':
                CHECK(board.drops == 1);
                board.drops = 0;
                break;
            default:
                CHECK(!"a step of a kind the test knows");
            }
        }
        CHECK(board.taken == board.n_sent);
    }
}

/* A phone: writes a request in fragments, and reads the answer's payload. */
static uint8_t phone_tx;

static size_t phone_exchange(td_chr_t chr, td_msg_t request, const uint8_t *cargo, size_t n, uint8_t *payload)
{
    uint8_t body[TD_BODY_MAX], frag[TD_FRAGMENT_MAX];
    size_t len = td_body_build(td_msg_table[request].opcode, ++phone_tx, cargo, n, NULL, 0, 0, body);
    board.n_sent = 0;
    for (int i = 0; i < td_fragment_count(len, TD_CHUNK_DEFAULT); i++) {
        size_t flen = td_fragment(body, len, phone_tx, TD_CHUNK_DEFAULT, i, frag);
        tandem_on_write(&board.pump, chr, frag, flen);
    }
    td_reassembly_t r;
    td_reassembly_reset(&r);
    td_message_t msg = {0};
    for (int i = 0; i < board.n_sent; i++) {
        if (td_reassembly_add(&r, board.sent[i].data, board.sent[i].len, &msg) == 1) {
            const td_msg_info_t *want = &td_msg_table[td_msg_table[request].pair];
            CHECK(msg.opcode == want->opcode && msg.tx_id == phone_tx && board.sent[i].chr == (td_chr_t)want->chr);
            memcpy(payload, msg.payload, msg.payload_len);
            return msg.payload_len;
        }
    }
    return 0;
}

/* The last two requests of a pairing, against a secret. True when the pump
 * confirmed it; *key is then the session's. */
static bool phone_confirm_key(const uint8_t secret[32], uint8_t key[32])
{
    uint8_t reply[TD_PAYLOAD_MAX], rq[TD_SIZE_JPAKE4_KEY_CONFIRMATION_REQUEST] = {0};
    uint8_t param[2] = {0, 0};
    if (phone_exchange(TD_CHR_AUTHORIZATION, TD_JPAKE3_SESSION_KEY_REQUEST, param, sizeof param, reply) != 18) {
        return false;
    }
    td_session_key(reply + 2, secret, key);
    memcpy(rq + 2, "phonenon", 8);
    td_hmac_sha256(key, 32, rq + 2, 8, rq + 18);
    if (phone_exchange(TD_CHR_AUTHORIZATION, TD_JPAKE4_KEY_CONFIRMATION_REQUEST, rq, sizeof rq, reply) != 50) {
        return false;
    }
    uint8_t digest[32];
    td_hmac_sha256(key, 32, reply + 2, 8, digest);
    CHECK(memcmp(digest, reply + 18, 32) == 0);
    return true;
}

/* All five requests, with this pairing code. True when the pump confirmed the key. */
static bool phone_pair(const char *code, uint8_t secret[32], uint8_t key[32])
{
    uint32_t seed = 4242;
    td_jpake_t *me = td_jpake_new(false, (const uint8_t *)code, strlen(code), counting_random, &seed);
    uint8_t mine[TD_JPAKE_ROUND1], theirs[TD_JPAKE_ROUND1], rq[2 + TD_JPAKE_HALF] = {0}, reply[TD_PAYLOAD_MAX];
    bool ok = td_jpake_write_round1(me, mine);
    memcpy(rq + 2, mine, TD_JPAKE_HALF);
    ok = ok && phone_exchange(TD_CHR_AUTHORIZATION, TD_JPAKE1A_REQUEST, rq, sizeof rq, reply) == 2 + TD_JPAKE_HALF;
    memcpy(theirs, reply + 2, TD_JPAKE_HALF);
    memcpy(rq + 2, mine + TD_JPAKE_HALF, TD_JPAKE_HALF);
    ok = ok && phone_exchange(TD_CHR_AUTHORIZATION, TD_JPAKE1B_REQUEST, rq, sizeof rq, reply) == 2 + TD_JPAKE_HALF;
    memcpy(theirs + TD_JPAKE_HALF, reply + 2, TD_JPAKE_HALF);
    ok = ok && td_jpake_read_round1(me, theirs);
    size_t len = 0;
    ok = ok && td_jpake_write_round2(me, rq + 2, TD_JPAKE_ROUND2_CLIENT, &len);
    ok = ok && phone_exchange(TD_CHR_AUTHORIZATION, TD_JPAKE2_REQUEST, rq, sizeof rq, reply) == 2 + TD_JPAKE_ROUND2_SERVER;
    ok = ok && td_jpake_read_round2(me, reply + 2, TD_JPAKE_ROUND2_SERVER) && td_jpake_secret(me, secret);
    td_jpake_free(me);
    return ok && phone_confirm_key(secret, key);
}

static void test_pairing(void)
{
    uint8_t secret[32], key[32], other[32];
    board_start(NULL);
    board_connect(23);
    CHECK(!board.pump.authenticated);
    CHECK(phone_pair("123456", secret, key));
    CHECK(board.pump.authenticated && board.pump.auth_key_len == 32 && memcmp(board.pump.auth_key, key, 32) == 0);
    CHECK(board.pump.st.paired && memcmp(board.pump.st.long_term_key, secret, 32) == 0);
    tandem_tick(&board.pump);
    CHECK(board.saves == 1 && board.saved.paired);

    /* The session ends with the connection; the pairing does not. */
    tandem_on_disconnect(&board.pump);
    CHECK(!board.pump.authenticated && board.pump.st.paired);
    board_connect(23);
    CHECK(phone_confirm_key(secret, other));
    CHECK(board.pump.authenticated && memcmp(other, key, 32) != 0); /* a new nonce, a new key */
    tandem_on_disconnect(&board.pump);

    /* The same pump after a restart, from what it saved. */
    tandem_state_t kept = board.saved;
    board_start(&kept);
    board_connect(23);
    CHECK(phone_confirm_key(secret, other) && board.pump.authenticated);
    tandem_on_disconnect(&board.pump);

    /* A secret that is not the pump's: no confirmation, and the phone is dropped. */
    board_connect(23);
    memset(other, 7, sizeof other);
    CHECK(!phone_confirm_key(other, key));
    CHECK(board.drops == 1 && !board.pump.connected && !board.pump.authenticated);

    /* Forgotten on the pump: the phone has to pair in full. */
    board.drops = 0;
    tandem_forget_pairing(&board.pump);
    board_connect(23);
    CHECK(!phone_confirm_key(secret, key));
    CHECK(board.drops == 1);
    board_connect(23);
    CHECK(phone_pair("123456", secret, key));
    tandem_on_disconnect(&board.pump);
}

static void test_pairing_refuses_a_wrong_code(void)
{
    uint8_t secret[32], key[32];
    board_start(NULL);
    board_connect(23);
    CHECK(!phone_pair("000000", secret, key));
    CHECK(board.drops == 1 && !board.pump.authenticated && !board.pump.st.paired);

    /* The code set on the panel is the one that pairs. */
    CHECK(!tandem_set_pairing_code(&board.pump, "12345"));
    CHECK(!tandem_set_pairing_code(&board.pump, "12345x"));
    CHECK(tandem_set_pairing_code(&board.pump, "000000"));
    board_connect(23);
    CHECK(phone_pair("000000", secret, key));
    CHECK(board.pump.authenticated);

    /* Out of turn: a round 2 with no round 1. */
    tandem_on_disconnect(&board.pump);
    board_connect(23);
    board.drops = 0;
    uint8_t rq[2 + TD_JPAKE_HALF] = {0}, reply[TD_PAYLOAD_MAX];
    CHECK(phone_exchange(TD_CHR_AUTHORIZATION, TD_JPAKE2_REQUEST, rq, sizeof rq, reply) == 0);
    CHECK(board.drops == 1);
}

static void test_link(void)
{
    board_start(NULL);
    /* Not discoverable: no connection. Leaving it while connected drops the phone. */
    tandem_set_pairing_state(&board.pump, TD_NOT_DISCOVERABLE);
    CHECK(!tandem_on_connect(&board.pump, 23));
    tandem_set_pairing_state(&board.pump, TD_DISCOVERABLE);
    CHECK(tandem_on_connect(&board.pump, 23));
    CHECK(!tandem_on_connect(&board.pump, 23)); /* one phone at a time */
    tandem_set_pairing_state(&board.pump, TD_NOT_DISCOVERABLE);
    CHECK(board.drops == 1 && !board.pump.connected);

    /* Nothing is sent on a characteristic the phone has not subscribed to. */
    tandem_set_pairing_state(&board.pump, TD_PAIR_STEP1);
    CHECK(tandem_on_connect(&board.pump, 23));
    uint8_t reply[TD_PAYLOAD_MAX];
    CHECK(phone_exchange(TD_CHR_CURRENT_STATUS, TD_API_VERSION_REQUEST, NULL, 0, reply) == 0);
    tandem_on_subscribe(&board.pump, TD_CHR_CURRENT_STATUS, true);
    CHECK(phone_exchange(TD_CHR_CURRENT_STATUS, TD_API_VERSION_REQUEST, NULL, 0, reply) == 4);
    td_api_version_response_t v;
    CHECK(td_api_version_response_parse(reply, 4, &v) && v.major_version == 3 && v.minor_version == 5);

    /* The pump's clock: seconds since 2008 in its own, local, time. */
    td_time_since_reset_response_t t;
    board.now_ms += 5000;
    CHECK(phone_exchange(TD_CHR_CURRENT_STATUS, TD_TIME_SINCE_RESET_REQUEST, NULL, 0, reply) == 8);
    CHECK(td_time_since_reset_response_parse(reply, 8, &t));
    CHECK(t.pump_time_since_reset == 5 && t.current_time == (uint32_t)(board.now_ms / 1000 - 1199145600));

    uint8_t md[3];
    td_manufacturer_data(TD_PAIR_STEP1, md);
    CHECK(md[0] == 0x00 && md[1] == 0x01 && md[2] == 0x11);
    td_manufacturer_data(TD_DISCOVERABLE, md);
    CHECK(md[2] == 0x10);
    char name[24];
    tandem_name(&board.pump.st, name);
    CHECK(strcmp(name, "Tandem Mobi 344") == 0);

    /* A new pump is its own: another serial and code each time. */
    tandem_state_t a, b;
    tandem_state_fresh(&a, &board_io);
    tandem_state_fresh(&b, &board_io);
    CHECK(tandem_state_valid(&a) && tandem_state_valid(&b));
    CHECK(strcmp(a.serial, b.serial) != 0 && strcmp(a.pairing_code, b.pairing_code) != 0);
    CHECK(strlen(a.serial) == 8 && strlen(a.pairing_code) == 6);
    a.magic = 0;
    CHECK(!tandem_state_valid(&a));
}

/* ---- the pump at work, where faketandem's own clock or size cannot be scripted ------------- */

static const uint8_t test_key[32] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

static void board_pair(void)
{
    board_connect(23);
    tandem_set_authenticated(&board.pump, test_key, sizeof test_key);
}

/* A request as an app sends it: signed if its message is. What the pump did
 * about it is then heard(), a thing at a time. */
static int heard_at;

static uint8_t phone_request(td_msg_t request, const uint8_t *cargo, size_t n)
{
    const td_msg_info_t *info = &td_msg_table[request];
    uint8_t body[TD_BODY_MAX], frag[TD_FRAGMENT_MAX];
    size_t len = td_body_build(info->opcode, ++phone_tx, cargo, n, (info->flags & TD_MSG_SIGNED) ? test_key : NULL,
                               sizeof test_key, 0, body);
    board.n_sent = heard_at = 0;
    for (int i = 0; i < td_fragment_count(len, TD_CHUNK_DEFAULT); i++) {
        size_t flen = td_fragment(body, len, phone_tx, TD_CHUNK_DEFAULT, i, frag);
        tandem_on_write(&board.pump, (td_chr_t)info->chr, frag, flen);
    }
    return phone_tx;
}

/* What the pump sent next: a qualifying event's bits, or a message (its
 * cargo without a signature). */
typedef struct {
    td_chr_t chr;
    uint32_t event;
    uint8_t opcode, tx_id;
    uint8_t cargo[TD_PAYLOAD_MAX];
    size_t len;
} heard_t;

static bool heard(heard_t *h)
{
    memset(h, 0, sizeof *h);
    td_reassembly_t r;
    td_reassembly_reset(&r);
    while (heard_at < board.n_sent) {
        const sent_t *s = &board.sent[heard_at++];
        h->chr = s->chr;
        if (s->chr == TD_CHR_QUALIFYING_EVENTS) {
            h->event = td_u32(s->data);
            return true;
        }
        td_message_t msg;
        if (td_reassembly_add(&r, s->data, s->len, &msg) == 1) {
            td_msg_t id = td_msg_find(s->chr, msg.opcode, false);
            bool is_signed = id != TD_MSG_COUNT && (td_msg_table[id].flags & TD_MSG_SIGNED);
            h->opcode = msg.opcode;
            h->tx_id = msg.tx_id;
            h->len = msg.payload_len - (is_signed ? TD_TRAILER : 0);
            memcpy(h->cargo, msg.payload, h->len);
            return true;
        }
    }
    return false;
}

static bool heard_event(uint32_t bits)
{
    heard_t h;
    return heard(&h) && h.chr == TD_CHR_QUALIFYING_EVENTS && h.event == bits;
}

static bool heard_message(td_msg_t id, uint8_t tx_id, const uint8_t *cargo, size_t n)
{
    heard_t h;
    return heard(&h) && h.chr == (td_chr_t)td_msg_table[id].chr && h.opcode == td_msg_table[id].opcode &&
           h.tx_id == tx_id && h.len == n && memcmp(h.cargo, cargo, n) == 0;
}

static bool heard_nothing(void)
{
    return heard_at == board.n_sent;
}

/* A request answered by its response with this cargo, and nothing else. */
static bool answered(td_msg_t request, const uint8_t *cargo, size_t n, const uint8_t *want, size_t want_len)
{
    uint8_t tx = phone_request(request, cargo, n);
    return heard_message((td_msg_t)td_msg_table[request].pair, tx, want, want_len) && heard_nothing();
}

static void seconds_pass(int n)
{
    board.n_sent = heard_at = 0;
    for (int i = 0; i < n; i++) {
        board.now_ms += 1000;
        tandem_tick(&board.pump);
    }
}

#define QE_REMAINING_INSULIN 262144u /* the qualifying event for the reservoir's level */

#define BYTES(...) (const uint8_t[]){__VA_ARGS__}, sizeof((const uint8_t[]){__VA_ARGS__})

static void test_state(void)
{
    /* The whole of it is one blob in flash. */
    CHECK(sizeof(tandem_state_t) <= 4096);
    tandem_state_t st;
    tandem_state_default(&st);
    CHECK(tandem_state_valid(&st));
    CHECK(st.reservoir == 200.0 && st.battery == 85 && st.profile_rate == 850 && st.n_profiles == 1);
    st.n_profiles = TD_IDP_PROFILES_MAX + 1;
    CHECK(!tandem_state_valid(&st));

    /* A change is saved at the next tick; what only drifts, every five minutes. */
    board_start(NULL);
    board_pair();
    seconds_pass(3);
    CHECK(board.saves == 0);
    uint8_t tx = phone_request(TD_BOLUS_PERMISSION_REQUEST, NULL, 0);
    CHECK(heard_message(TD_BOLUS_PERMISSION_RESPONSE, tx, BYTES(0, 1, 0, 0, 0, 0)));
    CHECK(board.saves == 0);
    seconds_pass(1);
    CHECK(board.saves == 1 && board.saved.next_bolus_id == 1);
    seconds_pass(295);
    CHECK(board.saves == 1);
    seconds_pass(5);
    CHECK(board.saves == 2 && board.saved.reservoir < 200.0 && board.saved.reservoir > 199.9);

    /* A pump started from what was saved goes on from there. */
    tandem_state_t saved = board.saved;
    board_start(&saved);
    board_pair();
    tx = phone_request(TD_BOLUS_PERMISSION_REQUEST, NULL, 0);
    CHECK(heard_message(TD_BOLUS_PERMISSION_RESPONSE, tx, BYTES(0, 2, 0, 0, 0, 0)));
    CHECK(board.pump.st.reservoir == saved.reservoir);

    /* The board's clock set (it starts before it knows the time) is not days of delivery. */
    board.now_ms += 400LL * 86400 * 1000;
    tandem_tick(&board.pump);
    CHECK(board.pump.st.reservoir == saved.reservoir && board.pump.st.battery == 85);
    seconds_pass(2);
    CHECK(board.pump.st.reservoir < saved.reservoir && board.pump.st.reservoir > saved.reservoir - 0.01);
}

/* More records than the pump saves, with no ring given: the oldest are gone, the numbers go on. */
static void test_history_ring(void)
{
    board_start(NULL);
    board_pair();
    for (int i = 0; i < 60; i++) {
        phone_request(TD_SUSPEND_PUMPING_REQUEST, NULL, 0);
        phone_request(TD_RESUME_PUMPING_REQUEST, NULL, 0);
    }
    CHECK(answered(TD_HISTORY_LOG_STATUS_REQUEST, NULL, 0, BYTES(96, 0, 0, 0, 25, 0, 0, 0, 120, 0, 0, 0)));

    uint8_t tx = phone_request(TD_HISTORY_LOG_REQUEST, BYTES(120, 0, 0, 0, 255));
    CHECK(heard_message(TD_HISTORY_LOG_RESPONSE, tx, BYTES(0, 1)));
    for (uint32_t seq = 120; seq >= 25; seq--) {
        heard_t h;
        CHECK(heard(&h) && h.chr == TD_CHR_HISTORY_LOG && h.opcode == TD_OP_HISTORY_LOG_STREAM_RESPONSE);
        CHECK(h.tx_id == tx);
        CHECK(h.len == 2 + TD_HISTORY_RECORD && h.cargo[0] == 1 && h.cargo[1] == 1);
        /* Suspended (11) at the odd numbers, resumed (12) at the even. */
        CHECK(td_u16(h.cargo + 2) == (seq % 2 ? 11 : 12) && td_u32(h.cargo + 8) == seq);
    }
    CHECK(heard_nothing());

    /* Records that have left the ring are not sent; the stream ids go on. */
    CHECK(answered(TD_HISTORY_LOG_REQUEST, BYTES(24, 0, 0, 0, 24), BYTES(0, 2)));
    tx = phone_request(TD_HISTORY_LOG_REQUEST, BYTES(26, 0, 0, 0, 10));
    CHECK(heard_message(TD_HISTORY_LOG_RESPONSE, tx, BYTES(0, 3)));
    heard_t h;
    CHECK(heard(&h) && td_u32(h.cargo + 8) == 26);
    CHECK(heard(&h) && td_u32(h.cargo + 8) == 25);
    CHECK(heard_nothing());

    /* The ring survives a restart. */
    seconds_pass(1);
    tandem_state_t saved = board.saved;
    board_start(&saved);
    board_pair();
    CHECK(answered(TD_HISTORY_LOG_STATUS_REQUEST, NULL, 0, BYTES(96, 0, 0, 0, 25, 0, 0, 0, 120, 0, 0, 0)));
    phone_request(TD_SUSPEND_PUMPING_REQUEST, NULL, 0);
    CHECK(answered(TD_HISTORY_LOG_STATUS_REQUEST, NULL, 0, BYTES(96, 0, 0, 0, 26, 0, 0, 0, 121, 0, 0, 0)));
}

/* With a ring from the platform the pump keeps as many records as it holds;
 * a restart starts the ring again from the ones that were saved. */
static void test_history_ring_from_the_platform(void)
{
    enum { CAPACITY = 300 };
    static uint8_t ring[CAPACITY][TD_HISTORY_STORED], small[TD_HISTORY_SAVED - 1][TD_HISTORY_STORED];
    board_start(NULL);
    tandem_history_ring(&board.pump, small, TD_HISTORY_SAVED - 1); /* less than it saves: no use */
    CHECK(board.pump.history_ring == NULL);
    tandem_history_ring(&board.pump, ring, CAPACITY);
    board_pair();
    for (int i = 0; i < 200; i++) {
        phone_request(TD_SUSPEND_PUMPING_REQUEST, NULL, 0);
        phone_request(TD_RESUME_PUMPING_REQUEST, NULL, 0);
    }
    /* 400 written, the newest 300 kept: 101 to 400. */
    CHECK(tandem_history_kept(&board.pump) == CAPACITY);
    CHECK(answered(TD_HISTORY_LOG_STATUS_REQUEST, NULL, 0, BYTES(0x2c, 1, 0, 0, 101, 0, 0, 0, 0x90, 1, 0, 0)));
    uint8_t tx = phone_request(TD_HISTORY_LOG_REQUEST, BYTES(103, 0, 0, 0, 5));
    CHECK(heard_message(TD_HISTORY_LOG_RESPONSE, tx, BYTES(0, 1)));
    for (uint32_t seq = 103; seq >= 101; seq--) {
        heard_t h;
        CHECK(heard(&h) && h.chr == TD_CHR_HISTORY_LOG && td_u32(h.cargo + 8) == seq);
        CHECK(td_u16(h.cargo + 2) == (seq % 2 ? 11 : 12));
    }
    CHECK(heard_nothing()); /* 100 and 99 have left the ring */

    /* After a restart: the 96 that were saved, and the ring fills again from there. */
    seconds_pass(1);
    tandem_state_t saved = board.saved;
    board_start(&saved);
    memset(ring, 0xee, sizeof ring);
    tandem_history_ring(&board.pump, ring, CAPACITY);
    board_pair();
    CHECK(tandem_history_kept(&board.pump) == TD_HISTORY_SAVED);
    CHECK(answered(TD_HISTORY_LOG_STATUS_REQUEST, NULL, 0, BYTES(96, 0, 0, 0, 0x31, 1, 0, 0, 0x90, 1, 0, 0)));
    tx = phone_request(TD_HISTORY_LOG_REQUEST, BYTES(0x31, 1, 0, 0, 2));
    CHECK(heard_message(TD_HISTORY_LOG_RESPONSE, tx, BYTES(0, 1)));
    heard_t h;
    CHECK(heard(&h) && td_u32(h.cargo + 8) == 305 && td_u16(h.cargo + 2) == 11);
    CHECK(heard_nothing());
    for (int i = 0; i < 5; i++) {
        phone_request(TD_SUSPEND_PUMPING_REQUEST, NULL, 0);
        phone_request(TD_RESUME_PUMPING_REQUEST, NULL, 0);
    }
    CHECK(tandem_history_kept(&board.pump) == TD_HISTORY_SAVED + 10);
    CHECK(answered(TD_HISTORY_LOG_STATUS_REQUEST, NULL, 0, BYTES(106, 0, 0, 0, 0x31, 1, 0, 0, 0x9a, 1, 0, 0)));
}

/* Changing the cartridge, as faketandem's pkg/handler/procedures.go times
 * it; here the steps fall due at ticks. */
static void test_cartridge_change(void)
{
    board_start(NULL);
    board_pair();
    tandem_t *p = &board.pump;
    const td_msg_t load_status = TD_LOAD_STATUS_REQUEST;

    /* Change cartridge mode: the pump draws its plunger back, and five seconds on says it is ready. */
    CHECK(!tandem_cartridge_ready(p) && !tandem_cartridge_insert(p, 250));
    phone_request(TD_SUSPEND_PUMPING_REQUEST, NULL, 0);
    uint8_t tx = phone_request(TD_ENTER_CHANGE_CARTRIDGE_MODE_REQUEST, NULL, 0);
    CHECK(heard_message(TD_ENTER_CHANGE_CARTRIDGE_MODE_RESPONSE, tx, BYTES(0)));
    CHECK(heard_message(TD_ENTER_CHANGE_CARTRIDGE_MODE_STATE_STREAM_RESPONSE, tx, BYTES(0)) && heard_nothing());
    CHECK(answered(load_status, NULL, 0, BYTES(1, 0, 0)));
    CHECK(!tandem_cartridge_insert(p, 250)); /* the old one cannot come out yet */
    seconds_pass(4);
    CHECK(heard_nothing());
    seconds_pass(1);
    CHECK(heard_message(TD_ENTER_CHANGE_CARTRIDGE_MODE_STATE_STREAM_RESPONSE, tx, BYTES(2)) && heard_nothing());
    seconds_pass(10);
    CHECK(heard_nothing());

    /* A new cartridge, of no more than the pump takes. Leaving the mode has the pump check it. */
    CHECK(!tandem_cartridge_insert(p, 301) && !tandem_cartridge_insert(p, 0) && tandem_cartridge_insert(p, 250));
    tx = phone_request(TD_EXIT_CHANGE_CARTRIDGE_MODE_REQUEST, NULL, 0);
    CHECK(heard_message(TD_EXIT_CHANGE_CARTRIDGE_MODE_RESPONSE, tx, BYTES(0)));
    CHECK(heard_message(TD_DETECTING_CARTRIDGE_STATE_STREAM_RESPONSE, tx, BYTES(0, 0)) && heard_nothing());
    for (int percent = 20; percent <= 80; percent += 20) {
        seconds_pass(1);
        CHECK(heard_message(TD_DETECTING_CARTRIDGE_STATE_STREAM_RESPONSE, tx, BYTES((uint8_t)percent, 0)));
        CHECK(heard_nothing());
        CHECK(p->st.reservoir == 200.0); /* not the new cartridge's yet */
    }
    seconds_pass(1);
    CHECK(heard_event(QE_REMAINING_INSULIN));
    CHECK(heard_message(TD_DETECTING_CARTRIDGE_STATE_STREAM_RESPONSE, tx, BYTES(100, 0)) && heard_nothing());
    CHECK(p->st.reservoir == 250.0);
    seconds_pass(5);
    CHECK(heard_nothing());
    CHECK(answered(load_status, NULL, 0, BYTES(1, 1, 0)));
    /* Until its tubing is filled there is no changing it again. */
    CHECK(answered(TD_ENTER_CHANGE_CARTRIDGE_MODE_REQUEST, NULL, 0, BYTES(1)));

    /* Filling the tubing: half a unit for each second the button is held. */
    CHECK(!tandem_fill_tubing_button(p, true));
    uint8_t fill_tx = phone_request(TD_ENTER_FILL_TUBING_MODE_REQUEST, NULL, 0);
    CHECK(heard_message(TD_ENTER_FILL_TUBING_MODE_RESPONSE, fill_tx, BYTES(0)) && heard_nothing());
    CHECK(answered(load_status, NULL, 0, BYTES(1, 2, 2)));
    board.n_sent = heard_at = 0;
    CHECK(tandem_fill_tubing_button(p, true));
    CHECK(heard_message(TD_FILL_TUBING_STATE_STREAM_RESPONSE, fill_tx, BYTES(1)) && heard_nothing());
    CHECK(answered(load_status, NULL, 0, BYTES(1, 2, 1)));
    seconds_pass(4);
    CHECK(heard_nothing());
    CHECK(tandem_fill_tubing_button(p, false));
    CHECK(heard_message(TD_FILL_TUBING_STATE_STREAM_RESPONSE, fill_tx, BYTES(0)) && heard_nothing());
    CHECK(p->st.reservoir == 248.0);
    tx = phone_request(TD_EXIT_FILL_TUBING_MODE_REQUEST, NULL, 0);
    CHECK(heard_event(QE_REMAINING_INSULIN));
    CHECK(heard_message(TD_EXIT_FILL_TUBING_MODE_RESPONSE, tx, BYTES(0)));
    CHECK(heard_message(TD_EXIT_FILL_TUBING_MODE_STATE_STREAM_RESPONSE, tx, BYTES(1)) && heard_nothing());
    CHECK(answered(load_status, NULL, 0, BYTES(0, 0, 0)));

    /* Filling the cannula: 0.3 U at a bolus's 0.05 U a second. */
    tx = phone_request(TD_FILL_CANNULA_REQUEST, BYTES(0x2c, 0x01));
    CHECK(heard_message(TD_FILL_CANNULA_RESPONSE, tx, BYTES(0)));
    CHECK(heard_message(TD_FILL_CANNULA_STATE_STREAM_RESPONSE, tx, BYTES(0)) && heard_nothing());
    CHECK(answered(load_status, NULL, 0, BYTES(1, 3, 0)));
    CHECK(answered(TD_FILL_CANNULA_REQUEST, BYTES(0x2c, 0x01), BYTES(1)));
    seconds_pass(5);
    CHECK(heard_nothing());
    seconds_pass(1);
    CHECK(heard_event(QE_REMAINING_INSULIN));
    CHECK(heard_message(TD_FILL_CANNULA_STATE_STREAM_RESPONSE, tx, BYTES(2)) && heard_nothing());
    CHECK(p->st.reservoir == 247.7);
    CHECK(answered(load_status, NULL, 0, BYTES(0, 0, 0)));

    /* The records of it: suspended, then the cartridge, the tubing and the cannula filled. */
    tx = phone_request(TD_HISTORY_LOG_REQUEST, BYTES(4, 0, 0, 0, 3));
    CHECK(heard_message(TD_HISTORY_LOG_RESPONSE, tx, BYTES(0, 1)));
    heard_t h;
    float units;
    CHECK(heard(&h) && td_u16(h.cargo + 2) == 61 && td_u32(h.cargo + 8) == 4 && td_u32(h.cargo + 16) == 3);
    units = td_f32(h.cargo + 12);
    CHECK(units == 0.3f);
    CHECK(heard(&h) && td_u16(h.cargo + 2) == 63 && td_u32(h.cargo + 8) == 3 && td_u32(h.cargo + 16) == 3);
    units = td_f32(h.cargo + 12);
    CHECK(units == 2.0f);
    CHECK(heard(&h) && td_u16(h.cargo + 2) == 33 && td_u32(h.cargo + 8) == 2 && td_u32(h.cargo + 12) == 250);
    units = td_f32(h.cargo + 16);
    CHECK(units == 250.0f && heard_nothing());

    /* A button held a minute is let go by the pump: thirty units, no more. */
    fill_tx = phone_request(TD_ENTER_FILL_TUBING_MODE_REQUEST, NULL, 0);
    CHECK(tandem_fill_tubing_button(p, true));
    seconds_pass(59);
    CHECK(heard_nothing());
    seconds_pass(1);
    CHECK(heard_message(TD_FILL_TUBING_STATE_STREAM_RESPONSE, fill_tx, BYTES(0)) && heard_nothing());
    seconds_pass(30);
    CHECK(heard_nothing() && p->st.reservoir == 217.7);

    /* Left open, fill tubing mode keeps the cartridge from being changed; a change with no
     * cartridge put in keeps what the reservoir held. */
    CHECK(answered(TD_ENTER_CHANGE_CARTRIDGE_MODE_REQUEST, NULL, 0, BYTES(1)));
    phone_request(TD_EXIT_FILL_TUBING_MODE_REQUEST, NULL, 0);
    tx = phone_request(TD_ENTER_CHANGE_CARTRIDGE_MODE_REQUEST, NULL, 0);
    board.n_sent = heard_at = 0;
    CHECK(tandem_cartridge_ready(p)); /* the control panel's own word for it */
    CHECK(heard_message(TD_ENTER_CHANGE_CARTRIDGE_MODE_STATE_STREAM_RESPONSE, tx, BYTES(2)) && heard_nothing());
    seconds_pass(6);
    CHECK(heard_nothing());
    phone_request(TD_EXIT_CHANGE_CARTRIDGE_MODE_REQUEST, NULL, 0);
    seconds_pass(5);
    CHECK(p->st.reservoir == 217.7);

    /* With no phone paired the steps go on, unheard. */
    phone_request(TD_ENTER_FILL_TUBING_MODE_REQUEST, NULL, 0);
    phone_request(TD_EXIT_FILL_TUBING_MODE_REQUEST, NULL, 0);
    phone_request(TD_FILL_CANNULA_REQUEST, BYTES(0x64, 0x00));
    tandem_on_disconnect(p);
    seconds_pass(3);
    CHECK(heard_nothing() && p->st.reservoir < 217.7 && !p->cartridge.cannula_filling);
}

static void test_panel_status(void)
{
    char json[1024];
    board_start(NULL);
    size_t n = tandem_status_json(&board.pump, json, sizeof json);
    CHECK(n > 0 && n == strlen(json) && json[0] == '{' && json[n - 1] == '}');
    CHECK(strstr(json, "\"name\":\"Tandem Mobi 344\"") != NULL);
    CHECK(strstr(json, "\"pairingCode\":\"123456\"") != NULL);
    CHECK(strstr(json, "\"reservoir\":200.00") != NULL);
    CHECK(strstr(json, "\"battery\":85") != NULL);
    CHECK(strstr(json, "\"suspended\":false") != NULL);
    CHECK(strstr(json, "\"alerts\":[]") != NULL);

    /* Every notification it can hold still fits what the panel reads into. */
    tandem_set_reservoir(&board.pump, 12.5);
    for (int bit = 0; bit < TD_ALERTS_MAX + 2; bit++) {
        tandem_raise(&board.pump, TD_NOTE_ALERT, (uint8_t)(40 + bit), 0);
    }
    n = tandem_status_json(&board.pump, json, sizeof json);
    CHECK(n > 0 && n < sizeof json - 64 && json[n - 2] == ']');
    CHECK(strstr(json, "\"reservoir\":12.50") != NULL);
    CHECK(strstr(json, "{\"category\":2,\"bit\":40}") != NULL);
    CHECK(tandem_status_json(&board.pump, json, 40) == 0);
}

int main(void)
{
    test_message_table();
    test_messages_against_faketandem();
    test_frames_against_faketandem();
    test_reassembly_refuses_damage();
    test_jpake_agrees_with_itself();
    test_sessions_against_faketandem();
    test_link();
    test_pairing();
    test_pairing_refuses_a_wrong_code();
    test_state();
    test_history_ring();
    test_history_ring_from_the_platform();
    test_cartridge_change();

    test_panel_status();

    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
