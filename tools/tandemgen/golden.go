package main

import (
	"bytes"
	"fmt"

	"github.com/jwoglom/faketandem/pkg/protocol"
)

type frameCase struct {
	name   string
	opcode uint8
	txID   uint8
	cargo  []byte
	signed bool
	key    []byte
	since  uint32
	chunk  int
}

func seq(n int, start byte) []byte {
	b := make([]byte, n)
	for i := range b {
		b[i] = start + byte(i)
	}
	return b
}

// frameCases are messages for faketandem's own framing to cut: one fragment
// and several, at the 20-byte notification and at a larger MTU's, unsigned
// and signed.
var frameCases = []frameCase{
	{name: "empty", opcode: 32, txID: 0, cargo: nil, chunk: 18},
	{name: "api_version", opcode: 33, txID: 3, cargo: []byte{3, 0, 5, 0}, chunk: 18},
	{name: "fills_one", opcode: 41, txID: 9, cargo: seq(13, 1), chunk: 18},
	{name: "two_fragments", opcode: 41, txID: 10, cargo: seq(14, 1), chunk: 18},
	{name: "jpake_sized", opcode: 33, txID: 200, cargo: seq(167, 7), chunk: 18},
	{name: "jpake_big_mtu", opcode: 33, txID: 201, cargo: seq(167, 7), chunk: 242},
	{name: "signed", opcode: 0x9f, txID: 17, cargo: []byte{0, 1, 2}, signed: true, key: seq(32, 0x40), since: 0x01020304, chunk: 18},
	{name: "signed_big_mtu", opcode: 0xa5, txID: 255, cargo: seq(30, 0x80), signed: true, key: seq(64, 0x10), since: 86400, chunk: 182},
}

func goldenHeader() []byte {
	var b bytes.Buffer
	b.WriteString(generatedNote)
	b.WriteString("/* What faketandem's own framing (pkg/protocol) makes of fixed messages. */\n")
	b.WriteString("#pragma once\n#include <stdbool.h>\n#include <stddef.h>\n#include <stdint.h>\n\n")
	b.WriteString("typedef struct {\n    const char *name;\n    uint8_t opcode, tx_id;\n    const uint8_t *cargo;\n    size_t cargo_len;\n" +
		"    bool is_signed;\n    const uint8_t *key;\n    size_t key_len;\n    uint32_t since_reset;\n    size_t chunk;\n" +
		"    const uint8_t *frames; /* each fragment after its length byte */\n    size_t frames_len;\n    int n_frames;\n} golden_td_frame_t;\n\n")
	var rows bytes.Buffer
	for _, c := range frameCases {
		fragments, err := protocol.EncodeMessage(protocol.MessageSpec{
			Opcode: c.opcode, TxID: c.txID, Cargo: c.cargo, Signed: c.signed, AuthKey: c.key,
			TimeSinceReset: c.since, MaxChunkPayload: c.chunk,
		})
		if err != nil {
			fail(fmt.Errorf("frame %s: %w", c.name, err))
		}
		var flat []byte
		for _, f := range fragments {
			flat = append(flat, byte(len(f)))
			flat = append(flat, f...)
		}
		array(&b, "golden_td_cargo_"+c.name, c.cargo)
		array(&b, "golden_td_key_"+c.name, c.key)
		array(&b, "golden_td_frames_"+c.name, flat)
		fmt.Fprintf(&rows, "    {\"%s\", %d, %d, golden_td_cargo_%s, %d, %v, golden_td_key_%s, %d, %dU, %d, golden_td_frames_%s, %d, %d},\n",
			c.name, c.opcode, c.txID, c.name, len(c.cargo), c.signed, c.name, len(c.key), c.since, c.chunk, c.name, len(flat), len(fragments))
	}
	b.WriteString("static const golden_td_frame_t golden_td_frames[] = {\n")
	b.Write(rows.Bytes())
	b.WriteString("};\n\n")
	transcripts(&b)
	return b.Bytes()
}

// transcripts writes each session as faketandem ran it: what was done to the
// pump, and after each step what the pump did.
func transcripts(b *bytes.Buffer) {
	b.WriteString("/* Sessions as faketandem's emulator answered them (tools/tandemgen/sessions.go),\n" +
		" * on a clock the script set. A step is something done to the pump (T: the\n" +
		" * clock, in Unix ms; K: a tick; C: a connection at an MTU; S: a subscription;\n" +
		" * W: a write; D: a disconnection; A: a session with this key; R: the\n" +
		" * reservoir set, at_ms its milliunits; B: the battery, number its percent;\n" +
		" * E: the pump raising a notification, chr its td_note_t, number its bit and\n" +
		" * at_ms a malfunction's fault code; Y: the basal cycle on or off; V: at_ms\n" +
		" * seconds, each the clock a second on and then a tick) or something\n" +
		" * the pump did in answer to the step before (N: a notification; X: dropped\n" +
		" * the phone). */\n")
	b.WriteString("typedef struct {\n    char kind;\n    uint8_t chr;\n    uint16_t number;\n    int64_t at_ms;\n" +
		"    const uint8_t *data;\n    size_t len;\n} golden_td_step_t;\n\n")
	b.WriteString("typedef struct {\n    const char *name;\n    const golden_td_step_t *steps;\n    size_t n;\n} golden_td_session_t;\n\n")
	var index bytes.Buffer
	for _, se := range sessions {
		g := newGoPump(sessionStart)
		steps := runSession(se, g)
		g.close()
		fmt.Fprintf(b, "static const golden_td_step_t golden_td_session_%s[] = {\n", se.name)
		count := 0
		line := func(kind byte, chr, number int, at int64, data []byte, note string) {
			fmt.Fprintf(b, "    {'%c', %d, %d, %dLL, %s, %d},%s\n", kind, chr, number, at, literal(data), len(data), comment(note))
			count++
		}
		clock := int64(0)
		for i := 0; i < len(steps); i++ {
			st := steps[i]
			// A run of seconds in which the pump did nothing is one step.
			quiet := 0
			for j := i; j+1 < len(steps) && quietSecond(steps[j], steps[j+1], clock+int64(quiet+1)*1000); j += 2 {
				quiet++
			}
			if quiet >= 2 {
				line('V', 0, 0, int64(quiet), nil, "")
				clock += int64(quiet) * 1000
				i += 2*quiet - 1
				continue
			}
			at := st.amount
			if st.kind == 'T' {
				at = st.at.UnixMilli()
				clock = at
			}
			line(st.kind, st.chr, st.number, at, st.data, st.note)
			for _, ev := range st.events {
				if ev.dropped {
					line('X', 0, 0, 0, nil, "")
				} else {
					line('N', ev.chr, 0, 0, ev.data, "")
				}
			}
		}
		b.WriteString("};\n")
		fmt.Fprintf(&index, "    {\"%s\", golden_td_session_%s, %d},\n", se.name, se.name, count)
	}
	b.WriteString("\nstatic const golden_td_session_t golden_td_sessions[] = {\n")
	b.Write(index.Bytes())
	b.WriteString("};\n")
	fmt.Fprintf(b, "\nstatic const uint8_t golden_td_session_key[%d] = {%s};\n", len(sessionKey), cBytes(sessionKey))
}

// quietSecond reports whether two steps are the clock moved on to at (Unix
// ms) and a tick, with the pump doing nothing at either.
func quietSecond(clock, tick step, at int64) bool {
	return clock.kind == 'T' && tick.kind == 'K' && clock.at.UnixMilli() == at && len(clock.events) == 0 && len(tick.events) == 0
}

func literal(p []byte) string {
	if len(p) == 0 {
		return "NULL"
	}
	return "(const uint8_t[]){" + cBytes(p) + "}"
}

func comment(note string) string {
	if note == "" {
		return ""
	}
	return " /* " + note + " */"
}

// array writes a byte array, with one zero element when empty, since C has no
// empty arrays.
func array(b *bytes.Buffer, name string, p []byte) {
	if len(p) == 0 {
		fmt.Fprintf(b, "static const uint8_t %s[1] = {0};\n", name)
		return
	}
	fmt.Fprintf(b, "static const uint8_t %s[%d] = {", name, len(p))
	for i, v := range p {
		if i%16 == 0 {
			b.WriteString("\n    ")
		}
		fmt.Fprintf(b, "0x%02x,", v)
	}
	b.WriteString("\n};\n")
}
