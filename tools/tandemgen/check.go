package main

import (
	"bytes"
	"crypto/rand"
	"encoding/hex"
	"fmt"
	"time"

	"github.com/jwoglom/faketandem/pkg/jpake"
	"github.com/jwoglom/faketandem/pkg/protocol"
	"github.com/jwoglom/faketandem/pkg/pumpx2/messages"
)

// check runs against the C pump (test/host/tandem_stdio): faketandem's own
// EC-JPAKE client pairs with it, and each session's answers are compared with
// faketandem's, live.
func check(binary string) {
	problems := 0
	for _, why := range checkPairing(binary) {
		fmt.Println("pairing:", why)
		problems++
	}
	for _, se := range sessions {
		g := newGoPump(sessionStart)
		c := newCPump(binary)
		for _, d := range differences(se.name, runSession(se, g), runSession(se, c)) {
			fmt.Println(d)
			problems++
		}
		g.close()
		c.close()
	}
	if problems > 0 {
		fail(fmt.Errorf("%d differences from faketandem", problems))
	}
	fmt.Printf("the C pump pairs with faketandem's client and answers %d sessions as faketandem does\n", len(sessions))
}

// phone is a phone's side of one connection to the C pump.
type phone struct {
	p  *cPump
	tx int
}

// exchange writes a request and returns the reply's payload, or nil if the
// pump did not answer, and whether it dropped the phone.
func (ph *phone) exchange(chr int, name string, params map[string]interface{}) (payload []byte, dropped bool) {
	_, payload, dropped = ph.exchangeSigned(chr, name, params, nil)
	return payload, dropped
}

// exchangeSigned is exchange for a signed request, signed under key, and
// gives the reply's opcode as well.
func (ph *phone) exchangeSigned(chr int, name string, params map[string]interface{}, key []byte) (opcode uint8, payload []byte, dropped bool) {
	ph.tx++
	var fragments []string
	for _, f := range encodeRequest(ph.tx, name, params, 23, key) {
		for _, ev := range ph.p.write(chr, f) {
			if ev.dropped {
				dropped = true
			} else if ev.chr != chrQualifyingEvents {
				// What the pump tells the phone of on its own is not the reply.
				fragments = append(fragments, hex.EncodeToString(ev.data))
			}
		}
	}
	if len(fragments) == 0 {
		return 0, nil, dropped
	}
	body, err := protocol.MessageBodyFromFragmentsHex(fragments)
	if err != nil {
		fail(err)
	}
	parsed, err := protocol.ParseMessageBody(body)
	if err != nil {
		fail(fmt.Errorf("the reply to %s is not a message: %w", name, err))
	}
	return parsed.Opcode, parsed.Payload, dropped
}

func challengeParams(b []byte) map[string]interface{} {
	return map[string]interface{}{"appInstanceId": 0, "centralChallenge": hex.EncodeToString(b)}
}

func confirmationParams(nonce, digest []byte) map[string]interface{} {
	return map[string]interface{}{
		"appInstanceId": 0, "nonce": hex.EncodeToString(nonce),
		"reserved": hex.EncodeToString(make([]byte, 8)), "hashDigest": hex.EncodeToString(digest),
	}
}

// pairInFull runs all five requests with faketandem's client, and returns the
// secret and the pump's round 3 nonce, or what went wrong.
func pairInFull(ph *phone, code string) (secret, nonce []byte, why string) {
	client := jpake.New(jpake.Client, jpake.PairingCodeToBytes(code), rand.Reader)
	round1, err := client.Round1()
	if err != nil {
		fail(err)
	}
	r1a, _ := ph.exchange(chrAuthorization, "Jpake1aRequest", challengeParams(round1[:165]))
	r1b, _ := ph.exchange(chrAuthorization, "Jpake1bRequest", challengeParams(round1[165:]))
	if len(r1a) != 167 || len(r1b) != 167 {
		return nil, nil, fmt.Sprintf("round 1 answered with %d and %d bytes, want 167 each", len(r1a), len(r1b))
	}
	if _, err := client.ReadRound1(append(append([]byte{}, r1a[2:]...), r1b[2:]...)); err != nil {
		return nil, nil, "faketandem's client refuses the pump's round 1: " + err.Error()
	}
	round2, err := client.Round2()
	if err != nil {
		fail(err)
	}
	r2, _ := ph.exchange(chrAuthorization, "Jpake2Request", challengeParams(round2))
	if len(r2) != 170 {
		return nil, nil, fmt.Sprintf("round 2 answered with %d bytes, want 170", len(r2))
	}
	if _, err := client.ReadRound2(r2[2:]); err != nil {
		return nil, nil, "faketandem's client refuses the pump's round 2: " + err.Error()
	}
	secret, err = client.DeriveSecret()
	if err != nil {
		fail(err)
	}
	nonce, why = confirmKey(ph, secret)
	return secret, nonce, why
}

// confirmKey runs the last two requests against a secret.
func confirmKey(ph *phone, secret []byte) (nonce []byte, why string) {
	r3, dropped := ph.exchange(chrAuthorization, "Jpake3SessionKeyRequest", map[string]interface{}{"cargo": "0000"})
	if len(r3) != 18 {
		return nil, fmt.Sprintf("Jpake3SessionKeyRequest answered with %d bytes (dropped: %v)", len(r3), dropped)
	}
	nonce = r3[2:10]
	mine := []byte{1, 2, 3, 4, 5, 6, 7, 8}
	r4, dropped := ph.exchange(chrAuthorization, "Jpake4KeyConfirmationRequest",
		confirmationParams(mine, jpake.KeyConfirmation(nonce, secret, mine)))
	if len(r4) != 50 {
		return nil, fmt.Sprintf("Jpake4KeyConfirmationRequest answered with %d bytes (dropped: %v)", len(r4), dropped)
	}
	if !bytes.Equal(r4[18:50], jpake.KeyConfirmation(nonce, secret, r4[2:10])) {
		return nil, "the pump's key confirmation does not verify"
	}
	return nonce, ""
}

func connectPhone(c *cPump) *phone {
	if ok, _ := c.connect(23); !ok {
		fail(fmt.Errorf("the C pump refused a connection"))
	}
	for chr := 0; chr < chrCount; chr++ {
		c.subscribe(chr, true)
	}
	return &phone{p: c}
}

func checkPairing(binary string) []string {
	var problems []string
	c := newCPump(binary)
	defer c.close()
	c.clock(time.Unix(1773480413, 0))

	// A first pairing, then the reconnect a paired phone makes: the last two
	// requests alone, against the kept secret.
	ph := connectPhone(c)
	secret, nonce, why := pairInFull(ph, "123456")
	if why != "" {
		return append(problems, why)
	}
	// The session's key is the one faketandem's client derives: a request
	// signed under it is taken, and one signed under another is refused.
	problems = append(problems, checkSigned(ph, jpake.SessionKey(nonce, secret))...)
	c.disconnect()
	for i := 0; i < 2; i++ {
		ph = connectPhone(c)
		if _, why := confirmKey(ph, secret); why != "" {
			problems = append(problems, "reconnecting: "+why)
		}
		c.disconnect()
	}

	// A secret the pump never agreed: no confirmation, and the phone is dropped.
	ph = connectPhone(c)
	if _, why := confirmKey(ph, bytes.Repeat([]byte{7}, 32)); why == "" {
		problems = append(problems, "the pump confirmed a secret that is not its own")
	}
	c.disconnect()

	// A wrong pairing code: every round is answered until the key
	// confirmation, as on a pump, and then the phone is dropped.
	ph = connectPhone(c)
	if _, _, why := pairInFull(ph, "654321"); why == "" {
		problems = append(problems, "the pump paired with the wrong code")
	}
	c.disconnect()

	// Many pairings: every message is the fixed length, whatever the numbers drawn.
	for i := 0; i < 40; i++ {
		ph = connectPhone(c)
		if _, _, why := pairInFull(ph, "123456"); why != "" {
			problems = append(problems, fmt.Sprintf("pairing %d: %s", i, why))
			break
		}
		c.disconnect()
	}
	return problems
}

// show prints a session as faketandem answers it, each message put back
// together and named: for reading what a script exercises.
func show(name string) {
	for _, se := range sessions {
		if se.name != name {
			continue
		}
		g := newGoPump(sessionStart)
		defer g.close()
		ticks := 0
		for i, st := range runSession(se, g) {
			if (st.kind == 'T' || st.kind == 'K') && len(st.events) == 0 {
				ticks++
				continue
			}
			if ticks > 0 {
				fmt.Printf("      ... %d quiet clock steps and ticks\n", ticks)
				ticks = 0
			}
			fmt.Printf("%4d  %s\n", i, describeStep(st))
			var body []byte
			for _, ev := range st.events {
				switch {
				case ev.dropped:
					fmt.Println("        dropped the phone")
				case ev.chr == chrQualifyingEvents:
					fmt.Printf("        qualifying event %x\n", ev.data)
				default:
					body = append(body, ev.data[2:]...)
					if ev.data[0] == 0 {
						fmt.Printf("        %s %s tx %d: %x\n", chrNames[ev.chr], messageName(ev.chr, body[0]), body[1], body[3:3+int(body[2])])
						body = nil
					}
				}
			}
		}
		return
	}
	fail(fmt.Errorf("no session %s", name))
}

func messageName(chr int, opcode byte) string {
	c, ok := messages.FromOpcode(int(int8(opcode)), messages.Characteristic(chrNames[chr]))
	if !ok {
		return fmt.Sprintf("opcode %d", opcode)
	}
	return c.Name
}

// checkSigned sends a signed request under the session key, then under
// another: the pump answers the first and refuses the second with an
// ErrorResponse (INVALID_AUTHENTICATION_ERROR), as faketandem does.
func checkSigned(ph *phone, key []byte) []string {
	var problems []string
	request, _ := messages.ClassByName("SuspendPumpingRequest")
	response, _ := messages.ClassByName("SuspendPumpingResponse")
	errorResponse, _ := messages.ClassByName("ErrorResponse")
	op, payload, _ := ph.exchangeSigned(chrControl, request.Name, nil, key)
	if op != uint8(response.Props.OpCode) {
		problems = append(problems, fmt.Sprintf("a request signed under the session key was answered by opcode %d (%x)", op, payload))
	}
	op, payload, _ = ph.exchangeSigned(chrControl, request.Name, nil, bytes.Repeat([]byte{0x5a}, len(key)))
	want := []byte{uint8(request.Props.OpCode), 9}
	if op != uint8(errorResponse.Props.OpCode) || !bytes.Equal(payload, want) {
		problems = append(problems, fmt.Sprintf("a request signed under another key was answered by opcode %d (%x), want ErrorResponse %x", op, payload, want))
	}
	return problems
}
