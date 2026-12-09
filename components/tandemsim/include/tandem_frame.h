/*
 * How a Tandem pump's messages travel: a body of opcode, transaction id,
 * payload length, payload and CRC-16, cut into fragments that each start with
 * how many more follow and the transaction id. A signed message's payload
 * ends in the pump's time since reset and an HMAC-SHA1 of everything before
 * it. Follows faketandem's pkg/protocol, which follows pumpX2's Packetize.
 *
 * Portable C: the HMAC is the platform's (tandem_crypto.h).
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TD_PAYLOAD_MAX 255                  /* the length byte's limit: cargo plus trailer */
#define TD_BODY_MAX (3 + TD_PAYLOAD_MAX + 2)
#define TD_TRAILER 24                       /* a signed payload's time since reset and HMAC-SHA1 */
#define TD_CHUNK_DEFAULT 18                 /* a 20-byte notification's share of the body */
#define TD_FRAGMENTS_MAX 16                 /* what the 4-bit remaining counter counts */
#define TD_FRAGMENT_MAX (2 + 512)

/* The CRC-16 (CCITT, 0xFFFF) of a body before its CRC, sent low byte first. */
uint16_t td_crc16(const uint8_t *p, size_t n);

/* How much of a body one notification carries at an ATT MTU: never less than
 * the 18 bytes a 23-byte MTU gives. */
size_t td_chunk_for_mtu(uint16_t att_mtu);

/* A message's body: the header, the cargo, the trailer when key is not NULL,
 * and the CRC. Returns its length, or 0 when the payload would pass 255 bytes. */
size_t td_body_build(uint8_t opcode, uint8_t tx_id, const uint8_t *cargo, size_t cargo_len, const uint8_t *key,
                     size_t key_len, uint32_t since_reset, uint8_t out[TD_BODY_MAX]);

/* Fragment i of n_fragments of a body cut chunk bytes at a time. Returns its
 * length, or 0 past the last. */
int td_fragment_count(size_t body_len, size_t chunk);
size_t td_fragment(const uint8_t *body, size_t body_len, uint8_t tx_id, size_t chunk, int i, uint8_t *out);

/* Fragments arriving on one characteristic, put back together. */
typedef struct {
    uint8_t body[TD_BODY_MAX];
    size_t len;
    uint8_t tx_id;
    uint8_t expected, got; /* fragments; expected 0: nothing under way */
} td_reassembly_t;

typedef struct {
    uint8_t opcode, tx_id;
    const uint8_t *payload; /* into the reassembly's body */
    size_t payload_len;
} td_message_t;

void td_reassembly_reset(td_reassembly_t *r);
/* Takes one fragment. Returns 1 with *msg set when it completes a message
 * whose length and CRC hold, 0 when more are to come, -1 when the fragment or
 * the message it completes is no good (the reassembly is then empty). */
int td_reassembly_add(td_reassembly_t *r, const uint8_t *fragment, size_t n, td_message_t *msg);

/* Whether a signed payload's HMAC is this key's. *since_reset is the time it carries. */
bool td_signature_ok(const td_message_t *msg, const uint8_t *key, size_t key_len, uint32_t *since_reset);
