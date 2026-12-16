/* Tandem message framing: see tandem_frame.h.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#include <string.h>

#include "tandem_crypto.h"
#include "tandem_frame.h"

uint16_t td_crc16(const uint8_t *p, size_t n)
{
    uint16_t crc = 0xffff;
    for (size_t i = 0; i < n; i++) {
        crc ^= (uint16_t)p[i] << 8;
        for (int bit = 0; bit < 8; bit++) {
            crc = (crc & 0x8000) ? (uint16_t)(crc << 1) ^ 0x1021 : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

size_t td_chunk_for_mtu(uint16_t att_mtu)
{
    /* A notification holds the MTU less ATT's 3 bytes; a fragment's own 2 come off that. */
    if (att_mtu < 23 + 1) {
        return TD_CHUNK_DEFAULT;
    }
    size_t chunk = (size_t)att_mtu - 3 - 2;
    return chunk > TD_FRAGMENT_MAX - 2 ? TD_FRAGMENT_MAX - 2 : chunk;
}

size_t td_body_build(uint8_t opcode, uint8_t tx_id, const uint8_t *cargo, size_t cargo_len, const uint8_t *key,
                     size_t key_len, uint32_t since_reset, uint8_t out[TD_BODY_MAX])
{
    size_t payload = cargo_len + (key ? TD_TRAILER : 0);
    if (payload > TD_PAYLOAD_MAX) {
        return 0;
    }
    out[0] = opcode;
    out[1] = tx_id;
    out[2] = (uint8_t)payload;
    if (cargo_len) {
        memcpy(out + 3, cargo, cargo_len);
    }
    size_t n = 3 + cargo_len;
    if (key) {
        out[n++] = (uint8_t)since_reset;
        out[n++] = (uint8_t)(since_reset >> 8);
        out[n++] = (uint8_t)(since_reset >> 16);
        out[n++] = (uint8_t)(since_reset >> 24);
        td_hmac_sha1(key, key_len, out, n, out + n);
        n += 20;
    }
    uint16_t crc = td_crc16(out, n);
    out[n++] = (uint8_t)crc;
    out[n++] = (uint8_t)(crc >> 8);
    return n;
}

int td_fragment_count(size_t body_len, size_t chunk)
{
    if (!chunk) {
        chunk = TD_CHUNK_DEFAULT;
    }
    int n = (int)((body_len + chunk - 1) / chunk);
    return n ? n : 1;
}

size_t td_fragment(const uint8_t *body, size_t body_len, uint8_t tx_id, size_t chunk, int i, uint8_t *out)
{
    if (!chunk) {
        chunk = TD_CHUNK_DEFAULT;
    }
    int total = td_fragment_count(body_len, chunk);
    if (i < 0 || i >= total) {
        return 0;
    }
    size_t start = (size_t)i * chunk;
    size_t len = body_len - start < chunk ? body_len - start : chunk;
    out[0] = (uint8_t)(total - i - 1);
    out[1] = tx_id;
    memcpy(out + 2, body + start, len);
    return 2 + len;
}

void td_reassembly_reset(td_reassembly_t *r)
{
    r->len = 0;
    r->expected = r->got = 0;
}

int td_reassembly_add(td_reassembly_t *r, const uint8_t *fragment, size_t n, td_message_t *msg)
{
    if (n < 2) {
        td_reassembly_reset(r);
        return -1;
    }
    /* A fragment under another transaction id starts over: the message
     * before it was abandoned. */
    if (!r->expected || fragment[1] != r->tx_id) {
        td_reassembly_reset(r);
        r->tx_id = fragment[1];
        r->expected = (uint8_t)((fragment[0] & 0x0f) + 1);
    }
    if (r->len + (n - 2) > sizeof r->body) {
        td_reassembly_reset(r);
        return -1;
    }
    memcpy(r->body + r->len, fragment + 2, n - 2);
    r->len += n - 2;
    if (++r->got < r->expected) {
        return 0;
    }
    size_t len = r->len;
    td_reassembly_reset(r);
    if (len < 5 || len != (size_t)3 + r->body[2] + 2) {
        return -1;
    }
    uint16_t crc = td_crc16(r->body, len - 2);
    if (r->body[len - 2] != (uint8_t)crc || r->body[len - 1] != (uint8_t)(crc >> 8)) {
        return -1;
    }
    msg->opcode = r->body[0];
    msg->tx_id = r->body[1];
    msg->payload = r->body + 3;
    msg->payload_len = r->body[2];
    return 1;
}

bool td_signature_ok(const td_message_t *msg, const uint8_t *key, size_t key_len, uint32_t *since_reset)
{
    if (msg->payload_len < TD_TRAILER || !key_len) {
        return false;
    }
    /* The HMAC covers the body from its opcode to the time since reset. */
    const uint8_t *body = msg->payload - 3;
    size_t covered = 3 + msg->payload_len - 20;
    uint8_t mac[20];
    td_hmac_sha1(key, key_len, body, covered, mac);
    const uint8_t *t = body + covered - 4;
    if (since_reset) {
        *since_reset = (uint32_t)t[0] | (uint32_t)t[1] << 8 | (uint32_t)t[2] << 16 | (uint32_t)t[3] << 24;
    }
    uint8_t diff = 0;
    for (int i = 0; i < 20; i++) {
        diff |= (uint8_t)(mac[i] ^ body[covered + i]);
    }
    return diff == 0;
}
