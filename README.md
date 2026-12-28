# ESP-Sim: an Omnipod DASH and Omnipod 5 pod, and Dexcom G6 and G7 CGM, simulator on the ESP32-S3 or ESP32-C3

> **Test equipment only.** ESP-Sim pretends to be an insulin pod, and
> optionally a CGM, so that controller apps (Loop, Trio and others using
> OmnipodKit, CGMBLEKit and G7SensorKit) can be developed and tested without
> real devices. It delivers no insulin, its glucose readings are made up, and
> nothing it reports reflects a real device. Never use it — or an app paired
> to it — for anyone's therapy. **Never let a phone that controls a real pump
> or pod read the simulated CGM:** the app would dose insulin from made-up
> numbers. This is not medical advice; talk to your care team about your own
> treatment.

This is a C port of the Go DASH simulator
([jeremybarnum/pod](https://github.com/jeremybarnum/pod) at
`a491a5e`, itself from [LoopKit/pod](https://github.com/loopkit/pod) and
0pen-dash) from a Raspberry Pi to an ESP32. It speaks the same Bluetooth
protocol — pairing, EAP-AKA sessions, encrypted pod commands — and serves the
same control panel, from a board that needs no Pi, no Linux and no Go.

It can also be an Omnipod 5 pod, and at the same time a Dexcom G6 or G7, or a
CareSens Air: see [Omnipod 5](#omnipod-5), [Dexcom G6 and G7](#dexcom-g6-and-g7)
and [CareSens Air](#caresens-air) below.

## Hardware

Any ESP32-S3 board with 8 MB of flash (developed on an ESP32-S3 QFN56 rev
v0.2 with 8 MB flash and 8 MB PSRAM, over its built-in USB serial/JTAG port).

An ESP32-C3 with 4 MB of flash works too, with less room to spare:

- **Memory.** The C3 has 400 KB of SRAM and no PSRAM. To leave the heap
  enough for Wi-Fi and Bluetooth together, the C3 build runs the Wi-Fi,
  Bluetooth controller, FreeRTOS and heap code from flash instead of IRAM
  (`sdkconfig.defaults.esp32c3`), and Wi-Fi keeps 6 receive buffers instead
  of 10. That is a little slower, and does not turn anything off. It keeps
  the last 16 KB of log for `GET /log`, not 32 KB (`CONFIG_ESPSIM_LOG_KB`).
  The log prints free heap, and its lowest point since boot, every five
  minutes: watch it if you add features. With a pod, a CGM, the screen and
  a phone connecting, about 50 KB is free. Heavy control-panel use (several
  requests at once, without a pause) takes it down for a moment: to 11 KB
  in testing.
- **Flash.** `partitions_4mb.csv` has the same layout as `partitions.csv`,
  with two 1.94 MB app slots instead of 3 MB. Firmware over Wi-Fi still works.
- **Screen.** Some C3 boards have a 0.42" SSD1306 OLED (72x40) on I2C, at
  0x3C on GPIO5 (SDA) and GPIO6 (SCL). The C3 build looks for one at boot and
  goes on without it if there is none. It shows:
  - line 1: the Wi-Fi network's name, then its address, 3 seconds each
  - line 2: the simulators running, such as `DASH+G7`
  - lines 3-4: each simulator in turn, 3 seconds each: its name, `conn`
    with a phone connected or `adv` while it waits for one, then its state
    (`unpaired`, `120.50U left`, `142 mg/dL`, a YpsoPump's pairing `PIN`).
    A CGM waiting for a phone shows its pairing code instead of `adv`: a
    G6's transmitter ID (`G6 tx 81AB7Q`), a G7's 2 characters after `DXCM`
    (`G7 tx 4F`: it advertises as `DXCM4F`), or a CareSens Air's 6-digit
    PIN (`Air pin 123456`).

  Text too long for the screen scrolls across. The S3 build has it off; turn
  it on, or change the pins, under ESP-Sim in `idf.py menuconfig`
  (`CONFIG_ESPSIM_DISPLAY`).

## Build and flash

You need [ESP-IDF v5.5](https://docs.espressif.com/projects/esp-idf/en/v5.5.6/esp32s3/get-started/)
(this was built with v5.5.6). On macOS, ESP-IDF's installer leaves out CMake
and Ninja: add them with `python $IDF_PATH/tools/idf_tools.py install cmake ninja`.

```bash
. ~/esp/esp-idf/export.sh
```

```bash
idf.py set-target esp32s3
```

```bash
idf.py -p /dev/cu.usbmodem1101 build flash monitor
```

(Use your board's port: `ls /dev/cu.usbmodem*`.)

For an ESP32-C3, build in its own directory, with its own `sdkconfig`, so the
S3 build is left as it is:

```bash
idf.py -B build-c3 -D SDKCONFIG=build-c3/sdkconfig set-target esp32c3
```

```bash
idf.py -B build-c3 -D SDKCONFIG=build-c3/sdkconfig -p /dev/cu.usbmodem101 build flash monitor
```

The settings for each chip are in `sdkconfig.defaults` (both) and
`sdkconfig.defaults.esp32s3` or `sdkconfig.defaults.esp32c3`. They are read
only when the `sdkconfig` is made: after changing one, delete
`build-c3/sdkconfig` (or `sdkconfig` for the S3) and build again.

**Local time.** The board keeps the local time of wherever its control panel
is opened: the panel sends the browser's time zone, and the board keeps it.
The simulated YpsoPump's clock follows: at start-up, at each network time
sync, and when the zone or daylight saving changes, it is set to local time
as a person would set it, with a date and time change in its history.

**Over Wi-Fi.** Once the board is on your network (or you are on its access
point), it serves its log and takes new firmware there. Anyone on the same
network can do both, as with the control panel: keep it to a network you
trust.

- `GET /log?since=N`: the board's last 32 KB of log (16 KB on a C3). The
  `X-Log-Next` header is the `N` for the next call.
- `POST /ota` with `build/esp_sim_dash.bin` (`build-c3/` for a C3) as the
  body: written to the other app slot, checked, and booted. An image built
  for the other chip is refused. If the new firmware does not stay up for a
  minute, the bootloader goes back to the one before.

```bash
tools/remote.sh log 192.168.1.50
```

```bash
tools/remote.sh flash 192.168.1.50
```

```bash
tools/remote.sh flash 192.168.1.50 build-c3
```

The flash is laid out in two app slots for this (`partitions.csv`). A board
flashed before then needs one USB flash to move to that layout; the saved
pump, CGM, Bluetooth bonds and Wi-Fi stay where they are and are kept.

### PSRAM

`sdkconfig.defaults.esp32s3` turns on the octal PSRAM of an ESP32-S3R8
(8 MB); the ESP32-C3 has none. The Medtrum record log lives there, which leaves the chip's internal
RAM to Wi-Fi, Bluetooth and the web server. A board without PSRAM still boots
and keeps a smaller log (see [Medtrum record log](#medtrum-record-log)).

The defaults only fill in a new `sdkconfig`. If your tree was built before
PSRAM was added here, its `sdkconfig` still has PSRAM off: turn it on before building, or delete
`sdkconfig` to start again from the defaults (that also drops anything you set
in `idf.py menuconfig`).

```bash
idf.py menuconfig
```

In *Component config → ESP PSRAM*, tick *Support for external, SPI-connected
RAM*. Under *SPI RAM config*, set the mode to *Octal Mode PSRAM* and tick
*Ignore PSRAM when not found*.

To check it on the board, look for `record log: 1024 records in PSRAM` in the
monitor at start-up, or *PSRAM free* on the settings page (`/settings`).
*None* there means the board has no PSRAM or the build has it off.

## Using it

At boot the board advertises as an unpaired DASH pod named ` :: Fake POD ::`.
Pair it from the app as a new Omnipod DASH pod.

**Control panel.** The serial console prints where it is:

- With no Wi-Fi network saved, the board runs its own access point,
  `ESP-Sim-Pod-XXXX` (the end of the board's MAC address). Its password is
  `esp-sim-pod` on every board (`ESPSIM_AP_PASSWORD` in `idf.py menuconfig`,
  8 to 16 characters); it is printed at boot too. Join it and open
  http://192.168.4.1/. Boards built before this used a password made from
  their MAC address, which their boot log shows.
- In the panel's Wi-Fi card, save your network: the board restarts, joins it,
  takes the time from NTP and prints its address.
- If the board cannot join the saved network for 60 seconds, at boot or after
  losing it, it goes back to its own access point: the same name, password and
  address as above. This covers a network that is not there, a wrong password,
  and a network that gives the board no address. The time is
  `ESPSIM_WIFI_JOIN_TIMEOUT` in `idf.py menuconfig`. The network stays saved,
  and the board looks for it again every 2 minutes, for up to 20 seconds. When
  it joins, the access point goes off. It does not look while a phone or
  computer is on its access point, so that it does not cut that one off. To go
  back sooner, leave the access point or restart the board; to use another
  network, save it in the Wi-Fi card.

The panel is the Go simulator's: set the reservoir, the pod's age, alerts and
faults, and make the next command go unanswered to test the app's recovery.
Its JSON API is unchanged — `GET /status`, `POST /command` with
`{"command": "changeReservoir"|"setActiveTime"|"setAlerts"|"setFault"|"crashNextCommand"|"resetPod", ...}` —
plus `POST /wifi` with `{"ssid": ..., "password": ...}` (empty to forget).

**State** is kept in flash: a reboot is the same pod, still paired.

**Time.** The pod's age and its delivery timing come from the clock. With a
Wi-Fi network the clock is set by NTP; without one it resumes from the pod's
last save, so it loses the time the board was off. The pod reports its
activation time in the zone set in `idf.py menuconfig` → *ESP-Sim DASH pod*
(UTC by default).

## Pages

The board serves a small set of pages. `/` and `/cgm` share one document and one
nav; `/pump` and `/settings` are their own pages.

| Page | What it is | Aliases |
|---|---|---|
| `/` | Home: what is simulated right now (the pump and the CGM, with each one's status), the firmware card and the pod's comms counters | |
| `/cgm` | The CGM page: the sensor selector, the sensor's own box (pairing code, states) and the glucose source with its settings (the same file as `/`) | `/g7` -> `/cgm` |
| `/pump` | The pump page: simulator selector and the pod, YpsoPump, Medtrum or Tandem controls | `/pod`, `/medtrum` -> `/pump` |
| `/settings` | Network, clock, firmware and reboot | |
| `/setup` | The captive portal's Wi-Fi-or-skip sheet | |

The JSON and form endpoints keep the panel's names: `GET /status` and
`POST /command` for the pod, `GET /ypso` and `POST /ypso` for the YpsoPump,
`GET /patch` and `POST /patch` for the Medtrum base, `GET /tandem` and
`POST /tandem` for the Tandem pump, and the CGM's
`/cgm/status` and `/cgm/command`. `GET /settings/status` is what the settings
page polls; `POST /settings/wifi` behaves like `/wifi`, `POST /settings/forget`
clears the saved network, `POST /settings/reboot` restarts, and
`POST /settings/pump` is the `pumpSelect` switch the pump page posts.
`POST /setup/wifi` saves the same network as `/wifi`, and
`POST /setup/dismiss` sets the dismissal cookie.

On the Medtrum base, `POST /patch` takes `medtrumSetSerial` (8 hex digits the
app accepts), `medtrumNewSerial` (a fresh one in the same model, so the app
forgets the base it paired with), `medtrumSetModel`, `medtrumSetReservoir`,
`medtrumSetState`, `medtrumSetFault`, `medtrumCrash` and `medtrumReset`.

### Medtrum record log

The simulated patch keeps a record log, as a real patch does, and answers the
app's history read (GetRecord) from it. Each patch's log starts at #1 with a
time sync at its first clock set, and the status advertises the newest record.
The patch writes:

- a time sync at **every** clock set (SetTime and SetTimeZone), with the clock
  before and after;
- a basal segment when the segment **ends**: the schedule a temp basal
  interrupts, a temp basal that runs out, is cancelled or is replaced, the
  running segment at a suspend (end reason 6), a stop (16), or a fault or
  max-limit halt set from the panel. So records are in write order, not time
  order;
- a bolus record when the bolus ends: cause 0 if it ran to its end, 32 if it
  was cancelled, replaced, stopped or the reservoir ran dry;
- an alarm record (code 4) right after a suspend's segment, and a type-8
  record (code 1) at a resume.

Delivered amounts are what the simulator took from the reservoir. No daily
total (type 9) is written, and a read never writes anything. A record the log
does not hold (0, past the newest, wrapped away, or another patch's id) is
answered with code `0xFE`. What a real patch answers there is not known, so the
code is made up to mean nothing to either reference app. The pump page marks
those answers **unverified**. The layouts and moments come from Rockit's
Medtrum driver and its bench runs on a real patch. Behaviour not confirmed on a
real patch is marked `VERIFY` in `components/medtrumpatch`.

On a board with PSRAM (an ESP32-S3R8), the log holds the newest 1024 records
there, about a whole patch's life at a temp basal every 5 minutes. A board
without PSRAM keeps only the newest 64, some 5 hours of that, which is enough
for an app that reads as it goes. **Only the newest 128 survive a restart of
the board** (NVS has no room for more). After a restart, an older record
answers as if the log had wrapped.

The base writes its changes to flash after it has answered the phone, at most
every 10 seconds, so a flash write never delays a command. A restart through
the control panel writes them first. A hard power cut can lose the last 10
seconds. The pump page's **Patch history** (`GET /patch/log`)
lists the records the patch wrote and the reads the app made, to compare with
the app's own history.

Firmware with the record log saves the Medtrum state in a new layout. The
first boot after updating keeps the base's serial and model but starts a fresh
patch: activate a new one from the app.

## Captive portal

With no saved network (or 60 seconds after the saved one cannot be joined, see
[Using it](#using-it)), the board
runs its own access point and answers the OS connectivity probes so the phone
shows the setup sheet:

- **Before dismissal:** Apple's `/hotspot-detect.html` gets the sheet itself;
  Android's `/generate_204` and `/gen_204`, Windows' `/connecttest.txt` and
  `/ncsi.txt`, and `/fwlink` answer `302` to `/setup`; `/` also redirects to
  `/setup`.
- **Dismissal:** `POST /setup/dismiss` sets
  `setup=done; Path=/; Max-Age=604800`. A successful join (`POST /setup/wifi`)
  sets the same cookie. The cookie is browser state only; the board keeps no
  server-side "dismissed" flag.
- **After dismissal, or with a joined network:** Apple gets `Success`, Android
  gets `204` with no body, Windows gets `Microsoft Connect Test` or
  `Microsoft NCSI`, and `/` serves the panel. `GET /setup` still serves the
  sheet directly.
- **Unknown app paths:** they fall through to the same portal handler, which
  answers `404`. The `/*` catch-all is registered last, so it never shadows a
  page.

A DNS responder listens on UDP 53 while the AP runs. Every A query is answered
with the AP address `192.168.4.1`, so any name the phone asks for lands on the
board; other query types get a NOERROR/no-record answer. It starts and stops
with the access point.

## One link per phone

The board is one radio playing two devices, the pump and the CGM. Its
Bluetooth controller (ESP32-S3; a RivieraWaves link layer in ROM) takes **one
link per central device**, across both advertising sets: while a phone is
linked to the simulated pump it cannot link to the simulated CGM, and the
other way round. The controller drops that phone's second connect without a
trace; the phone sees the connect time out (Android: status 147 or 133,
HCI 0x3E, "failed to establish"), and the board's log shows nothing. No host
setting changes this. Two different centrals (a phone on the pump and a watch
on the CGM) are not affected, and real devices, which are two radios, never do
this.

**For driver and app authors** testing one phone against both sims on one
board:

1. Close one link before connecting to the other: `disconnect()`, **wait for
   the disconnect callback**, then `close()`, and only then connect to the other
   device. Android keeps a link up for a while after an app has released it, and
   while it is up the board cannot take the phone's other connect.
2. Retry a failed connect once after about 0.5 s.

Or use two boards, one as the pump and one as the CGM.

What the board does to help: the CareSens Air hangs up about 300 ms after its
records have gone out (a panel setting, on by default); every advertising set
that is wanted and has nothing connected is started again if it goes off (a
link that never came up, or a pairing that stops all sets); and each set's
start and stop is logged with its device and address.

## Differences from the Go simulator

- **Deactivating** the pod from the app makes the board a new, unpaired pod.
  (The Go simulator exits and needs restarting with `-fresh`.) The panel's
  *New pod* button does the same.
- **"Crash" on the next command** reboots the board, which comes back as the
  same pod.
- **Malformed commands** (too short to parse) end the connection instead of
  crashing the simulator.
- Not ported: the websocket API for `ps2/pod_simulator_frontend`, and the
  ImpossiBLE transport for the iOS Simulator.
- Like the Go simulator's Bluetooth radio, the advertisement carries the pod's
  service UUIDs (including its fault and alert status) but no manufacturer data.

Everything else, including the Go code's quirks that apps already accept,
is kept byte for byte: see the tests.

## Layout

| Path | What |
|---|---|
| `components/cgmsim/` | The simulated Dexcom G6 transmitter and G7 sensor, the simulated CareSens Air (`air.c`), and the virtual person (`person.c`), as portable C |
| `components/ypsosim/` | The simulated YpsoPump, as portable C |
| `components/tandemsim/` | The simulated Tandem pump, as portable C: the message codec generated from faketandem (`tandem_msgs.h`), framing, pairing, the pump and its handlers |
| `components/portalsim/` | The captive-portal request decision, as portable C |
| `components/dashpod/` | The pod, as portable C: crypto (AES-CCM, CMAC, X25519, Milenage; AES, SHA-256 and P-256 from mbedTLS), messages, link layer, pairing (DASH and Omnipod 5), EAP-AKA, commands, responses, state machine |
| `main/` | The ESP32 side: NimBLE GATT and advertising for both devices (`ble.c`), the CGM's clock and commands (`cgm_app.c`), NVS (`store.c`), Wi-Fi and the HTTP panel (`panel.c`, `panel.html`) |
| `test/host/` | Host tests (macOS) |
| `tools/golden/` | Generates `test/host/golden_dash.h` by running the upstream Go code |
| `tools/o5golden/` | Generates `test/host/golden_o5.h` by running OmnipodKit's Omnipod 5 code |
| `tools/tandemgen/` | Generates the Tandem pump's message codec and `test/host/golden_tandem.h` from faketandem's Go code, and runs the C pump against faketandem |

## Tests

```bash
make -C test/host
```

The host tests run the same C core that runs on the board, with mbedTLS built
from ESP-IDF's copy. They check:

- CRC-32, AES-CMAC (RFC 4493), AES-CCM (RFC 3610), X25519 (RFC 7748) and
  Milenage (3GPP TS 35.208) against their published vectors;
- pairing, EAP-AKA, message encryption, every response type and the link
  layer's fragmentation byte for byte against the Go simulator's own output
  (`tools/golden/gen.sh` regenerates it from the pinned upstream commit);
- a whole run against a simulated phone: pairing, a session, commands,
  control-panel faults, a reconnect, a bad message, and deactivation.

The portal, DNS and screen lanes are separate: they need neither mbedTLS nor
ESP-IDF, so they build with plain `cc`.

On GitHub, `.github/workflows/ci.yml` builds the firmware in Espressif's
ESP-IDF image and runs every lane below on each pull request and on `main`,
and keeps the built firmware as an artifact of the run. It also regenerates
the Tandem pump's codec from faketandem and runs the C pump against it.

| Lane | Command | Covers |
|---|---|---|
| Core, CGM, YpsoPump (default) | `make -C test/host` | The pod core, the CGM (G6, G7, CareSens Air) and YpsoPump state machines |
| Medtrum | `make -C test/host medtrum` | The Medtrum patch, its record log, delivery draw and serial helpers |
| Tandem | `make -C test/host tandem` | The Tandem pump: every generated message against faketandem's Go types, framing, pairing, and faketandem's answers to 27 recorded sessions |
| Captive portal | `make -C test/host portal` | The portal decision matrix: Apple/Android/Windows probes, `/fwlink`, root and cookie, `/setup`, methods, NULL inputs |
| Bonds | `make -C test/host bonds` | Which bonds a pump or CGM swap forgets: one half only, each device once, the mark taken off |
| Wi-Fi fallback | `make -C test/host wifi` | When the board gives up on its saved network for its own access point, and when it looks again |
| DNS | `make -C test/host dns` | The DNS answer builder: compression pointer, trailing dot, non-A, truncated query, echoed id |
| Screen | `make -C test/host screen` | The status screen's picture: the lines, the turns, scrolling, pairing codes (`SHOW=1` prints the frames) |

## Omnipod 5

In the control panel's *Pod type* card, switch to Omnipod 5: the board
becomes a new, unpaired Omnipod 5 pod (and back to DASH the same way).

The Omnipod 5 side follows the controller that apps use,
[OmnipodKit](https://github.com/loopandlearn/OmnipodKit) (`8df3d7b`),
rather than the Python emulator in vicktor/openpod-5, whose pairing doesn't
match it. An Omnipod 5 pod speaks DASH's protocol with these differences, all
simulated:

- **Bluetooth:** it advertises one 128-bit UUID,
  `CE1F923D-C539-48EA-7300-0A<controller id>00` (`FFFFFFFE` before pairing),
  sends data on characteristic `…2443`, uses 244-byte packets and no RTS/CTS.
- **Pairing:** `SPS0` picks P-256 with certificates; `SPS1` exchanges P-256
  keys; conf and the LTK come from SHA-256; `SPS2.1` and `SPS2` exchange
  certificates (and signatures) encrypted with AES-CCM.
- **Certificates:** the pod's is self-signed with a P-256 key it makes when it
  becomes a new pod. OmnipodKit reads the key from it and checks the pod's
  signature, but not who issued it. No Insulet key or certificate is used or
  needed, and the pod doesn't check the phone's.
- **Commands:** signed (Type 4) commands are accepted (the signature isn't
  checked); responses carry the Omnipod CRC-16, which OmnipodKit checks for
  Omnipod 5; the version and setup responses say product 5.
- **AID setup commands** (`S3.9=8,G3.9`, `SE255.2=…`, `G3.11`…) are answered
  with the prefixes OmnipodKit expects; their values are not otherwise used.

What a real Omnipod 5 pod says in its AID answers, and its certificates'
contents, are not public: the simulator gives OmnipodKit what it checks.

## Tests (Omnipod 5)

`make -C test/host` also runs the Omnipod 5 tests: P-256 and the
certificate, AID answers, 244-byte packets, and, when `test/host/golden_o5.h`
is present, a comparison with OmnipodKit's own code and a whole pairing and
session against a simulated phone using OmnipodKit's messages.

`tools/o5golden` builds OmnipodKit's Omnipod 5 files (key exchange, packet
splitting, message encoding, CRC, AID commands) with stubs, runs them on fixed
inputs and writes `golden_o5.h`:

```bash
tools/o5golden/gen.sh
```

## Dexcom G6 and G7

> **Use a test phone.** The CGM's readings are whatever the panel says. A
> phone whose app reads them and also controls a real pump or pod would dose
> real insulin from them.

In the control panel's *CGM* card, start a new G6 transmitter or G7 sensor
(or none, the default). The board then shows up as two Bluetooth devices: the
pod, from its own address, and the CGM, from a random address of its own,
named like a Dexcom (`DexcomXX` for a G6, `DXCMXX` for a G7). The phone can be
connected to both at once.

The CGM follows the code apps use: LoopKit's
[CGMBLEKit](https://github.com/LoopKit/CGMBLEKit) (`776543f`) for the G6 and
[G7SensorKit](https://github.com/LoopKit/G7SensorKit) (`a03a295`) for the G7.

- **Readings** every 5 minutes, at the glucose and trend set in the panel (the
  trend moves the value at each reading, between 40 and 400 mg/dL).
- **Each reading** opens a minute of advertising. The phone connects, gets the
  reading (and any it missed: backfill), and the CGM hangs up, as the real
  ones do.
- **Two G6 slots,** as a real transmitter: the phone app (slot 2, and any app
  that only listens) and a receiver, pump or watch (slot 1) each get every
  reading. When one lets go the transmitter advertises again for the other
  (for 10 seconds if only the receiver slot is still due, since there may be
  none), and a slot that already has the reading is let go at once.
- **No Dexcom app is needed.** Both apps normally watch the Dexcom app talk to
  the sensor; the simulator sends the messages the Dexcom app's session would
  produce. A G6 app can also log in itself (CGMBLEKit's active mode, with the
  key made from the transmitter ID), start, stop and calibrate the sensor.
- **No Bluetooth pairing.** The CGM reports itself bonded without asking the
  phone to pair.
- **Sensor life:** warm-up (2 hours for a G6, 27 minutes for a G7, which the
  panel can skip), then 10 days (G6) or 10 days plus the 12-hour grace period
  (G7).
- **Testing the app:** set a state (failed, temporary issue, expired…), or
  turn on signal loss to miss readings and see them backfilled after.

**Glucose that moves like a person's.** In the CGM card, set *Glucose comes
from* to *A virtual person*. The person runs their own day: breakfast, lunch,
dinner and sometimes snacks, at varied times, each a food from a list with its
own carbohydrate and speed (juice fast, porridge steady, pizza late and long).
They treat their own lows, sometimes exercise, rise before dawn, and drift; the
sensor adds a few mg/dL of noise and the trend arrow follows the last 15
minutes. Their insulin is either their own (basal, and meal boluses that are
sometimes off in size or timing, plus the odd correction), or **only what the
simulated pump delivers**: then the AID's decisions show in the glucose. The
YpsoPump counts everything it delivers; the pod counts its boluses and its
running basal (its temp basals are not modelled yet). ISF, carb ratio and the
basal need are set in the panel. It is a toy model for exercising software,
not a physiological simulator: its numbers say nothing about any real person.

Its JSON API: `GET /cgm`, and `POST /cgm` with
`{"command": "cgmPattern", "pattern": 0|1, "source": 0|1, "isf": 45, "icr": 10, "basalNeed": 80}`,
`{"command": "cgmEat", "grams": 20}`, `{"command": "cgmExercise", "minutes": 45}`,
`{"command": "cgmNew", "kind": 0|6|7, "id": "81AB7Q"}`,
`{"command": "cgmGlucose", "glucose": 120, "trend": 10}` (tenths of mg/dL per
minute), `{"command": "cgmState", "state": 0}` (0: automatic),
`{"command": "cgmSignalLoss", "on": true}` or `{"command": "cgmSkipWarmup"}`.

The host tests check its messages against the byte vectors in CGMBLEKit's and
G7SensorKit's own tests, and run whole sessions (G7; G6 watched and G6 logged
in) against a simulated phone.

## CareSens Air

> **Use a test phone or watch.** The Air's readings are made up from the
> panel's glucose. A phone or watch whose app reads them and also controls a
> real pump or pod would dose real insulin from them. Test equipment only; not
> medical advice.

"CareSens Air" is a trademark of i-SENS, Inc. This simulator is an
independent tool, not made, checked or endorsed by i-SENS. It exists to test
a CareSens Air *driver* (rockit's) over a real radio, including a watch's PIN
pairing, without spending a real sensor: a real Air allows only one device
change.

In the *CGM* card, choose **CareSens Air**. The board advertises the Air's
scan service (`c4de9a20-5a9d-11e9-8647-d663bd873d93`) and the name `CSAir`
plus the serial's last 4 characters, from a random address of its own. The
serial is made up (`ZZSIM` and 7 digits unless you type one) and is not a real
sensor's; the 6-digit PIN is random unless you set it. The panel shows both.

Like a real sensor, it advertises in a **burst once a minute**: about 5
seconds, at the same second of every minute (the second its records are made
at, shown in the panel), and not at all while a link is up. A real sensor did
this on the bench (a worn sensor scanned from a Mac for 45 minutes: a 4.2-4.9 s
connectable burst each minute, within a quarter of a second of the same
second, and its records fell on that second, the burst about half a second
after). So a new record can be read in the burst of the minute it is made in,
a few seconds old. An app that connects only when it likes will miss most
bursts, as it would with the real sensor. The sim's clock ticks once a second, so its burst
edges are a second apart, not a quarter of one. Untick *Advertise as the
sensor* to advertise whenever there is room for a link, as before.

The protocol follows [Juggluco](https://github.com/j-kaltes/Juggluco)'s open
code (GPL-3.0-or-later: `AirGattCallback.java` and `air/{air.hpp,java.cpp}`),
which is the app side; the simulator is its mirror. Nothing here was compared
with a real sensor.

It was also checked against the vendor's own Android app (1.2.18) by reading
its decompiled code; nothing of it was run, and none of its code or keys is
here. That is again the app's side only. Where the two differ, the simulator
now gives what the vendor app accepts:

- the `C0 01` answer is 41 bytes from software 1.5 and 30 before it (the app
  reads that far; the bytes past the key check are ones it only logs, zero
  here);
- the sensor info's library version (byte 71) is 2: from 2 an app keeps the
  first 72, 157 and 205 bytes of the three payloads, and above 2 the vendor
  app asks for an app update and hangs up;
- the sensor info's advertising interval and duration (bytes 57 and 59), age
  and allowed list carry the vendor app's own defaults (300, 10, 18, 1). The
  app stores them and acts on none; their units are not stated, and a real
  sensor's values are not known here.

The vendor app says nothing about when the sensor advertises; the burst above
comes from the bench scan. The simulator still does not pass for a sensor to
the vendor app, on purpose: its manufacturer string and model are its own
(the app wants `i-SENS`).

- **GATT:** three services (`7bda`, `9a20`, `9dc2`) and Juggluco's ten
  characteristics: seven strings (serial, software revision "1.5" and so on),
  the record stream `9b74`, the control point `9ee4` and the handshake point
  `c61c`. The record stream and the control point need an encrypted link
  with a PIN-authenticated key; the strings and the handshake do not.
- **Bond:** LE passkey entry with the panel's PIN (the board injects it as a
  fixed passkey). Just Works is refused.
- **One bond slot:** a new pairing replaces the old bond and uses one device
  change (default 1, set in the panel). Past the limit, a pairing is refused
  ("Device Change limit exceeded"). An earlier bond holder cannot come back.
  A central with keys from another sensor is refused and its keys dropped.
- **One connection at a time** (or two, a panel setting).
- **Frames:** `C0 03` handshake (software 1.5); `C0 01` app info (41 bytes
  from 1.5, 30 before), with the key-check flag for 1.5 and the AES-CBC auth
  check from 1.4; `C0 02` start
  info; `C2 01/02/03` sensor info, 726 bytes in chunks that fit the MTU,
  closed by a big-endian CRC-16/CCITT (init `0xFFFF`); `C3 02` time sync;
  `C4 01` record count after a sequence number, then `C5 01` records; `CC 02`
  sensor ended; `CD 02` transmitter reset.
- **Records:** one every 5 minutes, each 30 raw ADC values (10 s apart), the
  sequence number, the sensor's clock, a made-up battery (a raw value the
  vendor app reads as about 6.3 V, well above its low-battery limit) and
  temperature. The
  last 12 hours (144 records) are kept and served from any sequence number.
  If the board was off, the gap is filled at the current value, as a sensor
  keeps recording. Until a `C3 02` the sensor's clock counts seconds from its
  start.
- **Synthetic raw values.** ADC = 1000 + 20 × mg/dL, on a line from the
  last record's glucose to this one's, with ±4 of noise. **This is not the
  vendor's mapping**, and the sensor info's factory values are made up too:
  an app running the real algorithm will not show the panel's glucose. The
  simulator tests the transport (pairing, frames, backfill), not glucose.
- **The vendor app key** for the `C0 01` check is never in this repository.
  Enter it in the panel (32 characters, or 64 hex digits); it is kept in the
  board's NVS on its own and never shown. With no key the check is skipped,
  the sensor answers "passed", and the panel says "skipped". A failed check
  answers 0 and that link gets no records. The host tests use a made-up key.
- **Panel switches:** a gap (records not stored, their numbers skipped), a
  CRC error in the sensor info, sensor ended (`C0 01` is answered with
  `CC 02`; also after 15 days), a transmitter reset (`CD 02`, the bond
  forgotten), the `C0 03` answer (device match, app ID or reconnect failed),
  the software revision (1.3, 1.4, 1.5), signal loss, and emptying the bond
  slot (with or without resetting the counter).
- **Read-only guard:** whether the sim accepts `C0 02` (start) and `C3 02`
  (time sync) is a panel setting. One it was set not to accept is answered
  but not applied; it, and any `C6`, `CC`, `CD` or unknown command from the
  central, is logged ("READ-ONLY GUARD") and counted on the panel.

**UNVERIFIED behaviours** (inferred from the CE manual, Juggluco's sensor page
and its code; each is a panel setting so a test can try either way):

1. The sensor keeps one bond, and a new pairing replaces it.
2. A counter allows one device change (`device_changes`, default 1), then
   refuses; the counter is in the sensor, not the vendor account.
3. Switching back to an earlier central fails, even with changes left.
4. The bond holder pairing again (it lost its keys) does not use a change
   (setting: "uses a change"). A holder that comes back from a new private
   address is known before the pairing by the identity its kept IRK resolves
   it to; a pairing the rules refuse leaves the holder's keys as they were.
5. One central at a time (setting: two).
6. A transmitter reset forgets the bond but not the counter.
7. Records are only sent when asked (`C4 01`, `C5 01`), not pushed on a held
   link (setting: push).
8. `C0 03`'s answer echoes the app ID; the key check fails into "no records".
9. The service each characteristic sits in; the advertisement's layout (the
   scan service in the advertisement, the name in the scan response); legacy
   pairing rather than Secure Connections; the sensor info's chunking (here
   up to 242 bytes, as the MTU allows); the clock before a time sync.

**Replaying a recorded session.** To check an app's own calculation against
known results, the Air can send a recorded session instead of its synthetic
values: the recording's sensor info (first in the `C2` info, laid out so that
the 72-, 157- and 205-byte copies rebuild it), its `C0 02` eapp and vref, and
each record's raw values and temperature, at the recording's times moved to
the sensor's start. No recording is kept in this repository. The firmware
carries one only when it is built with `AIR_REPLAY_DIR` naming a folder that
holds `air-replay.bin` (format in `components/cgmsim/include/air_replay.h`):

```bash
AIR_REPLAY_DIR=/path/to/folder idf.py reconfigure build
```

Then the panel offers *Replay the built-in recording* when starting a new Air,
optionally started up to 143 records (12 hours) ago, so that the first records
are there at once. Without `AIR_REPLAY_DIR` the build and the Air are as above.

A version 2 recording (`AIRRPL2`) also says, for each record, what an app's
calculation should show (a number, below or above range, a sensor state, or no
reading; the trend; and whether a fingerstick calibration may be offered for
it). The panel's *An app should show* line and the log give the newest one, so
a bench run can be compared with the app record by record. A calibration
itself is not simulated: it is a blood glucose the person enters in the app and
the app's calculation uses; nothing of it is sent to the sensor. The synthetic
values (no recording) come from a made-up mapping, not the sensor's own
calculation, so an app's numbers will not match the panel's glucose then.

**What the panel shows.** While the Air replays a recording, the panel's large
value, the overview and the board's screen show what an app should show for the
newest record of the recording, not the glucose model's value: the model's
number is not sent then, and the two differ. The panel also draws the simulated
sensor's **package code** (a GS1 data matrix with its serial, PIN, the sensor
info's expiry and a made-up sensor code), so an app's setup can scan it instead
of having the serial and PIN typed. It needs a 12-character serial.

Its JSON API is the CGM's (`GET /cgm/status`, `POST /cgm/command`):
`{"command": "cgmNew", "kind": 10, "serial": "", "pin": 123456}` (add `"replay": true, "ahead": 0`
to replay the built-in recording),
`{"command": "airPin", "pin": 123456}`,
`{"command": "airRules", "deviceChanges": 1, "maxConns": 1, "refusePrevious": true, "sameRepairCounts": false}`,
`{"command": "airBehaviour", "sw": 15, "handshakeResult": 0, "acceptStart": true, "acceptTime": true, "pushHeld": false}`,
`{"command": "airSwitches", "gap": false, "crcError": false, "ended": false}`,
`{"command": "airKey", "key": "…"}` (blank clears), `{"command": "airForgetBond", "resetChanges": false}`
and `{"command": "airReset"}`. The status carries an `air` object (never the key).

The host tests (`test/host/test_air.c`) check the CRC against its check value
and Juggluco's own form, the auth frame against an `openssl` vector with a
made-up key, the frames' layouts, the sensor info's chunking and CRC, the
12-hour store and backfill, gaps, the bond-slot and device-change rules, one
connection at a time, the guard, and the Air fed by the glucose model.

## YpsoPump

In the control panel's *Pump* card, choose *YpsoPump* and a firmware version;
the board restarts as a YpsoPump instead of the pod (one pump at a time, plus
the CGM). It follows the rockit YpsoPump driver (`rockit-driver-ypso`,
`docs/COMMAND-SPEC.md`).

| Firmware | What the driver sees |
|---|---|
| V05.02.03 | the hardware-validated pump: Crypto service (XChaCha20-Poly1305, counters), Control 1.4, 15-byte bolus with CRC, extended bolus, 44-byte bolus status, 20-byte system status with CRC, SAFEVAR history indexes |
| V35.01.00 | study firmware: as V05, plus the `_alt` characteristics |
| V65.00.06, V03.00.00 | OPN: no Crypto service (everything raw, unframed), Control 1.0 / 1.1, 8-byte SAFEVAR bolus, 13-byte bolus status, 18-byte system status, u16 history indexes, 10 % temp-basal steps |
| V02.00.00 | the oldest baseline: no Control service |

- **Keys:** the simulated pump makes its own random keys and sign-in password
  when it becomes a new pump. No real pump's key, password or vendor key is
  used.
- **Encryption (V05, V35):** the pump runs the key exchange an encrypted
  YpsoPump runs: the phone reads `NewPublicKey` (a fresh challenge and the
  pump's X25519 public key) and writes an authorisation blob to
  `WriteChallengeUtcAppPubKey`, sealed with a server key the pump trusts; both
  sides then hold the new session key (XChaCha20-Poly1305, counters from the
  bottom). A blob that does not open is refused `0x8A`, a counter not above the
  last exchange's `0x8B`. A stock pump trusts the vendor's server key; this one
  trusts its own, made at random on the board; the panel does not hand it
  out, so a phone cannot run the key exchange with it yet. The clear-text firmware
  (V65, V03, V02) needs none of this.
- **Bluetooth:** it advertises as `YpsoPump_<serial>` from the board's own
  address and bonds before anything but its version strings can be read. Like
  the real pump it pairs by passkey: when the phone asks for a code, the
  6-digit passkey appears at the top of the panel's *YpsoPump* card (and in
  the serial log); type that on the phone. If an earlier try left a stale
  pairing, forget the pump on the phone and press *Forget Bluetooth bonds*.
  Like the real pump it keeps bonds with up to 5 devices (phones, watches),
  forgetting the oldest when a sixth pairs, and talks to one at a time: it
  stops advertising while a device is connected. The CGM keeps its own bonds beside
  the pump's, so a watch can be bonded to both, and *Forget Bluetooth bonds*
  forgets only the pump's.
- **Sign-in password:** by default the simulated pump lets any phone in
  without its authorisation password (or with any password), so an app that
  has none for it works at once. A real pump never does this; untick *Let any
  phone in* in the *YpsoPump* card to refuse a phone without the pump's own
  password (`0x08`), like a real pump.
- **Simulated:** basal and temp basal (up to 500 % for up to 24 h, the limits it
  reports in settings 116-119; 100 % cancels; a second one while one
  runs is refused `0x86`), immediate, extended and combination boluses with
  progress, stop, the settings the driver reads (serial, basal profiles A/B,
  limits), the event history (a bolus or temp basal writes its `_RUNNING`
  entry when it starts and is rewritten in place, same sequence and start
  stamp, when it ends, as the pump does), counters, the clock, the error codes (`0x08`
  wrong password, `0x8A` wrong key, `0x8B` counter behind, `0x81`-`0x87`).
  The panel sets the reservoir (or no cartridge), battery, suspend, and
  restarts the pump (reboot counter +1).

The host tests check it against the driver spec's golden vectors (the pump
CRC and an XChaCha20 frame) and run whole sessions on encrypted and clear-text
firmware, and a key exchange made the way rockit makes it. Rockit has
connected to the clear-text firmware (V65); the key exchange has not yet run
against rockit itself.

## Tandem pump

In the pump page's *Simulate* card, choose *Tandem pump*: the board restarts
as a Tandem Mobi instead of the pod (one pump at a time, plus the CGM). Like
every pump here it delivers nothing: its cartridge, history and readings are
made up.

It follows [faketandem](https://github.com/jwoglom/faketandem), the Go
emulator, at the commit `tools/tandemgen/gen.sh` names. The messages are
[pumpX2](https://github.com/jwoglom/pumpX2)'s; the apps it is for are
controlX2 (pumpX2) and Loop and Trio (TandemKit).

- **Messages are generated, not ported.** faketandem publishes each message's
  cargo layout, derived from its own Go types and checked against them.
  `tools/tandemgen/gen.sh` turns that into `tandem_msgs.h`: an id, opcode,
  characteristic and size for each of pumpX2's 281 message classes, and a
  struct with a parse and an encode for the 253 whose layout is complete. The
  rest (the pairing messages, the history stream and a few with nested or
  variable parts) are built by hand where the pump uses them. After pumpX2 or
  faketandem changes, move the commit in `gen.sh` and run it again.
- **Bluetooth:** it advertises as `Tandem Mobi <the last three digits of its
  serial>` with the pump's service `0xFDFB` and Tandem's manufacturer data,
  whose last byte says whether the pump is showing its pairing code, and has a
  Mobi's services: Device Information, `0xFDFB` with its six characteristics,
  and `0xFDFA`. There is no Bluetooth passkey; if the phone asks to bond, it
  bonds without one.
- **Pairing:** the six-digit code is on the pump page. The pump runs EC-JPAKE
  on it in the five requests a Mobi takes, and both sides then sign with a
  session key made from the secret and a nonce of the pump's. A phone that has
  paired reconnects with the last two requests alone, against the secret the
  pump kept in flash; *Forget the phone's pairing* makes it pair again.
  As in faketandem, a signed request whose signature is not the session
  key's is answered with an `ErrorResponse` (`INVALID_AUTHENTICATION_ERROR`)
  and does nothing. Which code a real pump answers with is unconfirmed, and
  the three requests faketandem does not count as signed
  (`SetRuntimeConfigRequest`, `SetConfigurableFeatureRequest`,
  `JoinFSL3Request`) are not checked. With a
  wrong code every round is answered until the key confirmation, as on a pump,
  and then the phone is dropped. The 16-character pairing of older t:slim X2
  firmware is not there.
- **Simulated:** basal from the profile, temp rates and their expiry, boluses
  with progress, cancel and the pump's refusals, suspend and resume, insulin
  on board, the cartridge and battery running down with their low alerts,
  alerts and alarms and their dismissal, profiles and their segments,
  delivery limits, Control-IQ settings and modes, the clock, the history log
  with the records each of these writes, and a cartridge change with tubing
  and cannula fills. It answers 122 requests; the ones it has nothing behind
  (CGM readings, reminders) get the fixed answers faketandem gives.
- **The panel** sets the pairing code and mode, the cartridge and battery,
  has the pump raise an alert or an alarm, does the person's part of a
  cartridge change, and turns on the five-minute basal records a real pump
  writes (off, as in faketandem's own default, basal writes none).
  Its JSON API: `GET /tandem`, and `POST /tandem` with
  `{"command": "tandemPairingCode", "code": "123456"}`,
  `{"command": "tandemPairingState", "state": 0-3}`, `{"command": "tandemForget"}`,
  `{"command": "tandemNew"}`, `{"command": "tandemReservoir", "units": 150}`,
  `{"command": "tandemBattery", "percent": 40}`,
  `{"command": "tandemBasalCycle", "on": true}`,
  `{"command": "tandemRaise", "category": 3, "bit": 2}`,
  `{"command": "tandemCartridgeInsert", "units": 200}` or
  `{"command": "tandemFillButton", "down": true}`.

Where it parts from faketandem:

- The history log keeps its newest 1,024 records in memory (22 KB, taken
  only while the board is a Tandem pump; `ESPSIM_TANDEM_HISTORY` in
  `idf.py menuconfig`): with five-minute basal records on, about three and a
  half days. An ESP32-C3 keeps 256 (about 21 hours), as it has no PSRAM.
  Sequence numbers go on counting. The newest 96 are also saved to flash and
  are what the pump has after a restart. faketandem keeps them all.
- Insulin on board is not saved: after a restart it starts from nothing.
- The timed steps of a cartridge change fall due on the pump's once-a-second
  tick, so each can be up to a second later than faketandem's.
- Not here: faketandem's HTTP harness, fault injection, scenarios and request
  log.

**No phone app has paired with it yet.** On an ESP32-C3 board it starts,
advertises as `Tandem Mobi …`, and takes and drops Bluetooth connections;
the host tests below pass. On a C3 it leaves about 63 KB free when idle;
nonstop parallel control-panel requests took that to 29 KB in testing.

The host tests (`make -C test/host tandem`) check every generated message
against values faketandem's own Go types parsed, the framing against
faketandem's, pairing against a simulated phone, and replay 28 sessions that
`tools/tandemgen` recorded from faketandem's emulator on a clock the script
sets: the C pump has to answer each request byte for byte as faketandem did.
With Go installed, the same sessions run against faketandem live, and
faketandem's own EC-JPAKE client pairs with the C pump:

```bash
tools/tandemgen/gen.sh -check
```

`tools/tandemgen/gen.sh` alone regenerates the codec and the recorded
sessions. `FAKETANDEM_DIR=<checkout>` uses a local faketandem instead of
cloning the pinned commit.

CI runs `gen.sh -check` on every pull request against the pinned commit, and
once a day against faketandem's newest main (`.github/workflows/faketandem-latest.yml`,
which can also be run by hand). A failure in the daily run means faketandem
has changed in a way the C pump does not follow yet.

## License

GPL-3.0-or-later, as the code it was ported from. The CareSens Air's protocol
is ported from Juggluco (Copyright (C) 2021 Jaap Korthals Altes,
GPL-3.0-or-later); its vendor app key is not.
