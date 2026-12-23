package main

import (
	"bytes"
	"encoding/hex"
	"fmt"
	"strconv"
	"time"

	"github.com/jwoglom/faketandem/pkg/protocol"
	"github.com/jwoglom/faketandem/pkg/pumpx2/messages"
)

// A step is one thing a script did to a pump, and what the pump did back.
type step struct {
	kind   byte // T clock, K tick, C connect, S subscribe, W write, D disconnect, A session key, and the control panel's: R reservoir, B battery, E raise, Y basal cycle
	chr    int
	number int   // the MTU of a connect, 1 or 0 of a subscribe or the basal cycle, a battery's percent, a raised bit
	amount int64 // a reservoir's milliunits, a malfunction's fault code
	at     time.Time
	data   []byte
	note   string
	events []event
}

// script drives one pump and keeps what happened.
type script struct {
	p     pump
	now   time.Time
	tx    int
	mtu   int
	steps []step
}

// The moment every session starts at.
var sessionStart = time.Date(2026, 3, 14, 9, 26, 53, 0, time.UTC)

// sessionKey is the session key the scripted sessions run under, in place of
// a pairing, whose random numbers no two runs share.
var sessionKey = seq(32, 0xa0)

func (s *script) record(st step) { s.steps = append(s.steps, st) }

func (s *script) at(t time.Time) {
	s.now = t
	s.record(step{kind: 'T', at: t, events: s.p.clock(t)})
}

// advance moves the clock on a second at a time, ticking the pump at each.
func (s *script) advance(d time.Duration) {
	for ; d >= time.Second; d -= time.Second {
		s.at(s.now.Add(time.Second))
		s.record(step{kind: 'K', events: s.p.tick()})
	}
}

// jump moves the clock on in longer steps, with one tick at each: hours go
// by without a tick for every second of them.
func (s *script) jump(d, by time.Duration) {
	for ; d >= by; d -= by {
		s.at(s.now.Add(by))
		s.record(step{kind: 'K', events: s.p.tick()})
	}
}

func (s *script) subscribe(chr int, on bool) {
	n := 0
	if on {
		n = 1
	}
	s.record(step{kind: 'S', chr: chr, number: n, events: s.p.subscribe(chr, on)})
}

func (s *script) connect(mtu int) {
	s.mtu = mtu
	ok, ev := s.p.connect(mtu)
	if !ok {
		fail(fmt.Errorf("the pump refused the connection"))
	}
	s.record(step{kind: 'C', number: mtu, events: ev})
	for chr := 0; chr < chrCount; chr++ {
		s.record(step{kind: 'S', chr: chr, number: 1, events: s.p.subscribe(chr, true)})
	}
}

func (s *script) disconnect() { s.record(step{kind: 'D', events: s.p.disconnect()}) }

func (s *script) key(k []byte) { s.record(step{kind: 'A', data: k, events: s.p.key(k)}) }

// The control panel: what a pump's user, or the pump itself, does to it.

// reservoir sets what the reservoir holds, in milliunits.
func (s *script) reservoir(milliunits int64) {
	s.record(step{kind: 'R', amount: milliunits, events: s.p.reservoir(milliunits)})
}

func (s *script) battery(percent int) {
	s.record(step{kind: 'B', number: percent, events: s.p.battery(percent)})
}

// raise has the pump raise a notification: category is td_note_t's (1
// reminder, 2 alert, 3 alarm, 4 CGM alert, 5 malfunction, with its fault code).
func (s *script) raise(category, bit int, fault uint32) {
	s.record(step{kind: 'E', chr: category, number: bit, amount: int64(fault), events: s.p.raise(category, bit, fault)})
}

// basalCycle turns the five-minute basal cycle and its history records on or off.
func (s *script) basalCycle(on bool) {
	n := 0
	if on {
		n = 1
	}
	s.record(step{kind: 'Y', number: n, events: s.p.basalCycle(on)})
}

// raw writes bytes as they are.
func (s *script) raw(chr int, note string, data []byte) {
	s.record(step{kind: 'W', chr: chr, data: data, note: note, events: s.p.write(chr, data)})
}

// request writes a request as a phone would: built by faketandem's own
// message types, under the next transaction id, in fragments of the link's size.
func (s *script) request(chr int, name string, params map[string]interface{}) {
	s.requestSignedWith(chr, name, params, sessionKey)
}

// requestSignedWith is request, with a signed request's HMAC made under this
// key: one the pump does not hold, to see what it makes of a bad signature.
func (s *script) requestSignedWith(chr int, name string, params map[string]interface{}, key []byte) {
	s.tx = (s.tx + 1) % 256
	note := name
	if !bytes.Equal(key, sessionKey) {
		note += " signed under another key"
	}
	for _, fragment := range encodeRequest(s.tx, name, params, s.mtu, key) {
		s.raw(chr, note, fragment)
	}
}

// cargo writes a request with these bytes as its cargo, whatever its message
// would make of them: for requests faketandem's own types cannot build by
// field (or refuse to), and for cargo of the wrong length.
func (s *script) cargo(chr int, name string, cargo []byte) {
	c, ok := messages.ClassByName(name)
	if !ok {
		fail(fmt.Errorf("no message %s", name))
	}
	s.tx = (s.tx + 1) % 256
	chunk := 18
	if s.mtu > 23 {
		chunk = s.mtu - 5
	}
	fragments, err := protocol.EncodeMessage(protocol.MessageSpec{
		Opcode: uint8(c.Props.OpCode), TxID: uint8(s.tx), Cargo: cargo, Signed: c.Props.Signed,
		AuthKey: sessionKey, MaxChunkPayload: chunk,
	})
	if err != nil {
		fail(fmt.Errorf("encoding %s: %w", name, err))
	}
	for _, fragment := range fragments {
		s.raw(chr, name, fragment)
	}
}

// encodeRequest builds a request with faketandem's message types. A signed
// request carries an HMAC under key, as an app's carries one under the
// session key, and not under the placeholder cliparser falls back to: both
// pumps refuse a signed request that does not verify.
func encodeRequest(tx int, name string, params map[string]interface{}, mtu int, key []byte) [][]byte {
	env := messages.Env{AuthenticationKey: string(key)}
	if mtu > 23 {
		env.MaxChunkSize = strconv.Itoa(mtu - 5)
	}
	encoded, err := messages.Encode(tx, name, params, env)
	if err != nil {
		fail(fmt.Errorf("encoding %s: %w", name, err))
	}
	var out [][]byte
	for _, p := range encoded.Packets {
		b, err := hex.DecodeString(p)
		if err != nil {
			fail(err)
		}
		out = append(out, b)
	}
	return out
}

// A session is a named script.
type session struct {
	name string
	run  func(s *script)
}

func runSession(se session, p pump) []step {
	s := &script{p: p}
	se.run(s)
	return s.steps
}

// differences lists where two runs of one session parted.
func differences(name string, want, got []step) []string {
	var out []string
	if len(want) != len(got) {
		return []string{fmt.Sprintf("%s: %d steps against %d", name, len(want), len(got))}
	}
	for i := range want {
		w, g := want[i], got[i]
		same := len(w.events) == len(g.events)
		for j := 0; same && j < len(w.events); j++ {
			same = w.events[j].dropped == g.events[j].dropped && w.events[j].chr == g.events[j].chr &&
				bytes.Equal(w.events[j].data, g.events[j].data)
		}
		if !same {
			out = append(out, fmt.Sprintf("%s, step %d (%s):\n    faketandem: %v\n    the C pump: %v", name, i, describeStep(w), w.events, g.events))
		}
	}
	return out
}

func describeStep(st step) string {
	switch st.kind {
	case 'T':
		return "clock " + st.at.Format(time.RFC3339)
	case 'K':
		return "tick"
	case 'C':
		return fmt.Sprintf("connect, MTU %d", st.number)
	case 'S':
		return "subscribe " + chrNames[st.chr]
	case 'W':
		return fmt.Sprintf("write %s on %s: %x", st.note, chrNames[st.chr], st.data)
	case 'D':
		return "disconnect"
	case 'A':
		return "session key"
	case 'R':
		return fmt.Sprintf("reservoir %d mU", st.amount)
	case 'B':
		return fmt.Sprintf("battery %d%%", st.number)
	case 'E':
		return fmt.Sprintf("raise %d bit %d", st.chr, st.number)
	case 'Y':
		return fmt.Sprintf("basal cycle %d", st.number)
	}
	return string(st.kind)
}
