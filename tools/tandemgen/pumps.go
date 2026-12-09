package main

import (
	"bufio"
	"encoding/hex"
	"fmt"
	"io"
	"os/exec"
	"strings"
	"time"

	"github.com/jwoglom/faketandem/pkg/bluetooth"
	"github.com/jwoglom/faketandem/pkg/emulator"
	"github.com/jwoglom/faketandem/pkg/state"
)

// The characteristics, numbered as tandem_msgs.h's td_chr_t.
const (
	chrCurrentStatus = iota
	chrHistoryLog
	chrAuthorization
	chrControl
	chrControlStream
	chrQualifyingEvents
	chrCount
)

var chrNames = []string{"CURRENT_STATUS", "HISTORY_LOG", "AUTHORIZATION", "CONTROL", "CONTROL_STREAM", "QUALIFYING_EVENTS"}

var toFaketandem = map[int]bluetooth.CharacteristicType{
	chrCurrentStatus:    bluetooth.CharCurrentStatus,
	chrHistoryLog:       bluetooth.CharHistoryLog,
	chrAuthorization:    bluetooth.CharAuthorization,
	chrControl:          bluetooth.CharControl,
	chrControlStream:    bluetooth.CharControlStream,
	chrQualifyingEvents: bluetooth.CharQualifyingEvents,
}

func fromFaketandem(c bluetooth.CharacteristicType) int {
	for mine, theirs := range toFaketandem {
		if theirs == c {
			return mine
		}
	}
	panic(fmt.Sprintf("tandemgen: characteristic %v", c))
}

// event is something a pump did: a notification, or dropping the phone.
type event struct {
	dropped bool
	chr     int
	data    []byte
}

func (e event) String() string {
	if e.dropped {
		return "dropped the phone"
	}
	return fmt.Sprintf("notify %s %x", chrNames[e.chr], e.data)
}

// pump is either implementation, driven a step at a time. Each step returns
// what the pump did in answer.
type pump interface {
	clock(t time.Time) []event
	tick() []event
	connect(mtu int) (bool, []event)
	subscribe(chr int, on bool) []event
	write(chr int, data []byte) []event
	disconnect() []event
	key(k []byte) []event
	reservoir(milliunits int64) []event
	battery(percent int) []event
	raise(category, bit int, fault uint32) []event
	basalCycle(on bool) []event
	close()
}

// ---- faketandem ---------------------------------------------------------------

// goPump is faketandem's emulator on a clock the script sets, so that what it
// answers does not depend on when it runs.
type goPump struct {
	state     *state.PumpState
	manual    *state.ManualClock
	emu       *emulator.Emulator
	transport *bluetooth.HostedTransport
	events    []event
}

func (g *goPump) Notify(c bluetooth.CharacteristicType, data []byte) error {
	g.events = append(g.events, event{chr: fromFaketandem(c), data: append([]byte{}, data...)})
	return nil
}

func (g *goPump) Disconnect() {
	g.events = append(g.events, event{dropped: true})
	g.transport.CentralDisconnected()
}

func (g *goPump) Advertise(bluetooth.PairingState) {}

func newGoPump(start time.Time) *goPump {
	g := &goPump{}
	g.state = state.NewPumpState()
	// Frozen: a manual clock that runs counts the real nanoseconds since it
	// was last set, and a bolus's progress and the time since reset would
	// round one way or the other by them.
	g.manual = state.NewFrozenClock(start)
	g.state.SetClock(g.manual)
	g.state.SetPumpTimeZone(time.UTC)
	g.state.Reservoir.LastFill = start
	g.state.Cartridge.LastPrime = start
	g.transport = bluetooth.NewHosted(g)
	emu, err := emulator.New(emulator.Options{Transport: g.transport, PumpState: g.state})
	if err != nil {
		fail(err)
	}
	g.emu = emu
	emu.Attach(nil)
	emu.Simulator.Rebase()
	g.state.UpdateTimeSinceReset()
	if err := g.transport.SetPairingState(bluetooth.PairingStatePairStep1); err != nil {
		fail(err)
	}
	return g
}

func (g *goPump) take() []event {
	out := g.events
	g.events = nil
	return out
}

func (g *goPump) clock(t time.Time) []event {
	g.manual.Set(t)
	g.state.UpdateTimeSinceReset()
	return g.take()
}

func (g *goPump) tick() []event {
	g.state.UpdateTimeSinceReset()
	g.emu.Simulator.Tick()
	return g.take()
}

func (g *goPump) connect(mtu int) (bool, []event) {
	ok := g.transport.CentralConnected(mtu)
	return ok, g.take()
}

func (g *goPump) subscribe(chr int, on bool) []event {
	g.transport.Subscribed(toFaketandem[chr], on)
	return g.take()
}

func (g *goPump) write(chr int, data []byte) []event {
	g.transport.Written(toFaketandem[chr], data)
	return g.take()
}

func (g *goPump) disconnect() []event {
	g.transport.CentralDisconnected()
	return g.take()
}

func (g *goPump) key(k []byte) []event {
	g.state.SetAuthenticated(k)
	return g.take()
}

func (g *goPump) reservoir(milliunits int64) []event {
	g.state.SetReservoirLevel(float64(milliunits) / 1000)
	return g.take()
}

func (g *goPump) battery(percent int) []event {
	g.state.SetBatteryLevel(percent)
	return g.take()
}

// raise is what faketandem's harness does for POST /api/state/alert and its kin.
func (g *goPump) raise(category, bit int, fault uint32) []event {
	raised, ok := g.state.RaiseNotification(state.Alert{
		Type: state.AlertNotification, Category: state.NotificationCategory(category), Bit: uint(bit), FaultID: fault,
	}, "harness")
	if ok {
		_ = g.emu.Router.GetQualifyingEventsNotifier().NotifyAlert(raised)
	}
	return g.take()
}

func (g *goPump) basalCycle(on bool) []event {
	g.state.SetBasalCycleEnabled(on)
	return g.take()
}

func (g *goPump) close() { g.emu.Close() }

// ---- the C pump -----------------------------------------------------------------

// cPump is test/host/tandem_stdio: the C pump behind standard input and output.
type cPump struct {
	cmd   *exec.Cmd
	in    io.WriteCloser
	out   *bufio.Scanner
	logs  []string
	quiet bool
}

func newCPump(binary string) *cPump {
	cmd := exec.Command(binary)
	in, err := cmd.StdinPipe()
	if err != nil {
		fail(err)
	}
	out, err := cmd.StdoutPipe()
	if err != nil {
		fail(err)
	}
	if err := cmd.Start(); err != nil {
		fail(fmt.Errorf("%s: %w (build it with make -C test/host tandem_stdio)", binary, err))
	}
	scanner := bufio.NewScanner(out)
	scanner.Buffer(make([]byte, 1<<16), 1<<20)
	return &cPump{cmd: cmd, in: in, out: scanner}
}

// run sends one command and reads the pump's lines to its "ok".
func (c *cPump) run(format string, args ...interface{}) (events []event, refused bool) {
	if _, err := fmt.Fprintf(c.in, format+"\n", args...); err != nil {
		fail(fmt.Errorf("the C pump is gone: %w", err))
	}
	for c.out.Scan() {
		line := c.out.Text()
		switch {
		case line == "ok":
			return events, refused
		case line == "refused":
			refused = true
		case line == "dropped":
			events = append(events, event{dropped: true})
		case strings.HasPrefix(line, "log "):
			c.logs = append(c.logs, line[4:])
		case strings.HasPrefix(line, "notify "):
			var chr int
			var data string
			if _, err := fmt.Sscanf(line, "notify %d %s", &chr, &data); err != nil {
				fail(fmt.Errorf("the C pump said %q", line))
			}
			b, err := hex.DecodeString(data)
			if err != nil {
				fail(fmt.Errorf("the C pump said %q", line))
			}
			events = append(events, event{chr: chr, data: b})
		default:
			fail(fmt.Errorf("the C pump said %q", line))
		}
	}
	fail(fmt.Errorf("the C pump stopped answering (after %q)", fmt.Sprintf(format, args...)))
	return nil, false
}

func (c *cPump) clock(t time.Time) []event {
	ev, _ := c.run("clock %d", t.UnixMilli())
	return ev
}

func (c *cPump) tick() []event {
	ev, _ := c.run("tick")
	return ev
}

func (c *cPump) connect(mtu int) (bool, []event) {
	ev, refused := c.run("connect %d", mtu)
	return !refused, ev
}

func (c *cPump) subscribe(chr int, on bool) []event {
	n := 0
	if on {
		n = 1
	}
	ev, _ := c.run("subscribe %d %d", chr, n)
	return ev
}

func (c *cPump) write(chr int, data []byte) []event {
	ev, _ := c.run("write %d %x", chr, data)
	return ev
}

func (c *cPump) disconnect() []event {
	ev, _ := c.run("disconnect")
	return ev
}

func (c *cPump) key(k []byte) []event {
	ev, _ := c.run("key %x", k)
	return ev
}

func (c *cPump) reservoir(milliunits int64) []event {
	ev, _ := c.run("reservoir %d", milliunits)
	return ev
}

func (c *cPump) battery(percent int) []event {
	ev, _ := c.run("battery %d", percent)
	return ev
}

func (c *cPump) raise(category, bit int, fault uint32) []event {
	ev, _ := c.run("raise %d %d %d", category, bit, fault)
	return ev
}

func (c *cPump) basalCycle(on bool) []event {
	n := 0
	if on {
		n = 1
	}
	ev, _ := c.run("basalcycle %d", n)
	return ev
}

func (c *cPump) close() {
	_ = c.in.Close()
	_ = c.cmd.Wait()
}
