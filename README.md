# atlantic_v5

An ESPHome external component that decodes, and optionally intercepts, the
serial bus between the HMI control panel and the MAIN controller board of an
Atlantic/Thermor "V5" domestic hot water heat pump (Explorer V5 class units,
believed to also apply to equivalent OEM-rebadged V5 units).

**Built for [AquaMQTT](https://github.com/tspopp/AquaMQTT) hardware.** There is
no board specific to this component. An AquaMQTT interface board is what it
expects to be wired to, see ["Boards"](#boards) for the wiring.

Full protocol knowledge lives in [`docs/protocol.md`](docs/protocol.md) (the
authoritative wire-format spec) and the domain vocabulary in
[`GLOSSARY.md`](GLOSSARY.md). This README is the user-facing companion: install,
wire it up, know its limits.

## Prior art and credits

This component exists because of work done elsewhere first:

- **[AquaMQTT](https://github.com/tspopp/AquaMQTT)** by
  [@tspopp](https://github.com/tspopp) and contributors — the original
  MQTT bridge for Groupe Atlantic DHW heat pumps, and the source of the
  hardware this component runs on (see "Boards" below). Apache-2.0.
- **[AquaMQTT PR #127, "Support V5 protocol"](https://github.com/tspopp/AquaMQTT/pull/127)**
  by [@wowtor](https://github.com/wowtor) — the first working V5
  implementation, developed against real Explorer V5 hardware, together with
  its own protocol notes. Every field description in
  [`docs/protocol.md`](docs/protocol.md) was cross-checked against it. That PR
  is also where the idea of an ESPHome port was raised, by its participants.

This is an independent implementation, not a fork or a port: the decode,
framing, relay and entity code here was written against the ESPHome component
model from scratch. What it took from the above is protocol knowledge,
hardware, and the confidence that MITM on this bus works at all.

## Status

Core decode, listener mode, MITM relay + rewrite, and diagnostics are all
implemented, covered by the host test suite (`ctest`, see below) and by
capture replay against real and synthetic bus traffic, and run on
revision-2.0 hardware against a live bus. What's left is called out
explicitly in "Hardware-only acceptance" below.

## Installation

```yaml
external_components:
  - source: github://jsimonetti/esphome-atlantic_v5@v0.2
    components: [atlantic_v5]
```

The entity names documented below are the ones v0.2 publishes. v0.1 spelled
four of them differently (`firmware_version`, `serial_number`, `hmi_version`,
and had no `product_code`), so pinning an older tag will reject this config.

Requires the `esp-idf` framework (not Arduino) — this component owns UART and,
in MITM mode, GPIO-matrix configuration directly, which needs esp-idf's driver
API. Target must be an ESP32 or ESP32-S3 for MITM mode (see below); listener
mode runs on any ESP32 variant, including single-UART parts.

## Modes

### `listener` — read-only tap

The bus stays wired directly between HMI and MAIN; the component taps it with
a single RX line and only ever reads.

```yaml
atlantic_v5:
  id: dhw
  mode: listener
  hmi:               # or `main:` — exactly one side block, `rx_pin` only
    uart_num: 1
    rx_pin: GPIO7
```

`tx_pin` is rejected in this mode and `tx_enable_pin` is unused — the component
never drives the bus in `listener`. A `select: control_mode` or
`number: forced_temperature` entity is rejected at compile time too (see
"Control (MITM only)" below); there's nothing to
rewrite without a second UART sitting in the middle.

### `mitm` — relay + optional rewrite

The direct HMI–MAIN wire is cut; HMI connects to one transceiver, MAIN to the
other, and the component relays every frame between them on a dedicated,
pinned FreeRTOS task, with an optional rewrite of one of two known frames (see
"Control (MITM only)").

```yaml
atlantic_v5:
  id: dhw
  mode: mitm
  hmi:
    uart_num: 1
    rx_pin: GPIO7
    tx_pin: GPIO8
    tx_enable_pin: GPIO10   # omit only if your transceiver has no DIR pin
    one_wire_mirror: true
  main:
    uart_num: 2
    rx_pin: GPIO5
    tx_pin: GPIO6
    tx_enable_pin: GPIO9
    one_wire_mirror: true
```

On the AquaMQTT revision-2.0 board, `tx_pin`, `tx_enable_pin` and
`one_wire_mirror: true` are all required on **both** sides — see "Wiring".

Both `hmi:` and `main:` are required, each needs a `tx_pin`, and the target
needs two UART ports free besides the console (UART0) — **MITM is rejected at
compile time on ESP32-C3/S2**, which only have one spare port. `relay_core`
(default: 1 on dual-core targets, pinned automatically) is rejected on
single-core targets, where the relay task instead runs with no core affinity
and the log carries a best-effort warning.

## Wiring

The bus itself is 38400 baud, 8N1, half-duplex, single-wire — not a level
your ESP32 GPIOs can safely share directly with the heat pump's electronics.
Each side needs its own transceiver sitting between the ESP32 UART and the HMI
or MAIN connector. How that transceiver drives the wire is the one piece of
wiring variation this component has to be told about.

### Boards

The electrical problem is identical to the one
[AquaMQTT](https://github.com/tspopp/AquaMQTT) solves for the older (V3/V4)
Groupe Atlantic protocols, which is why its hardware works here unchanged —
the V5 protocol differs, the wiring does not. See
[AquaMQTT's `pcb/` directory](https://github.com/tspopp/AquaMQTT/tree/main/pcb)
for the board designs and
[its `WIRING.md`](https://github.com/tspopp/AquaMQTT/blob/main/WIRING.md) for
how to get at the HMI–MAIN link inside the unit.

The two published revisions need different settings, because they solve the
level-shifting problem in different ways: revision 2.0 uses a pair of
direction-controlled transceivers, revision 1.0 a level converter with
open-collector transistor drivers. Pick the section below that matches your
board.

Revision 2.0 is the only board this component has been run on, and it has been
run in both modes — `mode: listener` for the `real_*` captures under
`test/captures/`, and `mode: mitm` inline on a live appliance. The revision-1.0
settings below are read off that revision's design and have never been
exercised here.

The data pins are the same on both revisions; only revision 2.0 adds the two
direction pins:

| Signal | MAIN | HMI |
| --- | --- | --- |
| RX | GPIO5 | GPIO7 |
| TX | GPIO6 | GPIO8 |
| TX-enable (DIR, revision 2.0 only) | GPIO9 | GPIO10 |

These are raw ESP32-S3 chip GPIO numbers, which is what this component needs —
it drives the ESP-IDF UART driver directly, so no Arduino pin remap applies.
AquaMQTT's own `Configuration.h` spells the same six nets twice: once as raw
GPIO (its `ENV_DEVKIT_ESP32` branch, matching the table above) and once as
Arduino Nano ESP32 logical pins (D2/D3, D4/D5, D6/D7). Reading the latter and
remapping it a second time yields GPIO18/GPIO21 for the direction pins — a
plausible-looking but wrong mapping this project carried for a while.

On both revisions the passthrough jumper must be **installed** for
`mode: listener` and **removed** for `mode: mitm`.

#### Revision 2.0 — transceivers with a direction pin

```yaml
  hmi:
    uart_num: 1
    rx_pin: GPIO7
    tx_pin: GPIO8
    tx_enable_pin: GPIO10
    one_wire_mirror: true
  main:
    uart_num: 2
    rx_pin: GPIO5
    tx_pin: GPIO6
    tx_enable_pin: GPIO9
    one_wire_mirror: true
```

In `mode: mitm`, all three of `tx_pin`, `tx_enable_pin` and
`one_wire_mirror: true` are **required on both sides**. This is Case A and
Case C together, and neither is optional here:

- Both of the transceiver's bus-side pins land on the one physical bus wire,
  under a single shared direction pin. While transmitting, the RX pin must
  carry the TX signal too, or the transceiver's two channels drive the wire
  against each other. While receiving, the UART's TX output is detached from
  its pin and the pin is held at the idle mark level instead. That last part
  is not optional and is the one thing the datasheet will not tell you:
  *releasing* the TX pin rather than driving it lets the line float, and
  reception degrades into near-random bytes (mostly `0x00`, the rest with a
  single bit set). That is what `one_wire_mirror` does.
- The direction pin is held low by a pulldown on the board, so leaving
  `tx_enable_pin` unset parks it in receive forever and nothing you write can
  ever reach the bus.

Getting any of this wrong doesn't degrade gracefully: the far end stops
answering altogether, and the heat pump falls back to its electric heater.

In `mode: listener`, declare one side with **only** `rx_pin`. `tx_pin` is
rejected there: listener never drives the bus, so the UART's TX output has no
business being attached to a pin that the transceiver may be driving.

#### Revision 1.0 — level converter with open-collector drivers

**Untested.** Nobody on this project has run this revision, in either mode.
What follows is derived from the board design, not from use — treat it as a
starting point rather than a known-good configuration.

```yaml
  hmi:
    uart_num: 1
    rx_pin: GPIO7
    tx_pin: GPIO8
  main:
    uart_num: 2
    rx_pin: GPIO5
    tx_pin: GPIO6
```

No `tx_enable_pin` and no `one_wire_mirror` — this is plain Case B. The
revision has no direction line anywhere, and does not need one: its transmit
path is an open-collector transistor stage onto a pulled-up wire, so the board
releases the bus whenever the UART's TX line idles high. Receive is a
level-shifted tap on that same wire.

Do **not** set `one_wire_mirror: true` here. The RX pin sits behind a
bidirectional level-converter channel whose far side is on the bus, so driving
it would pull the bus low a second time, in parallel with the transistor stage
and with different edge timing.

`mode: mitm` logs a warning when neither side sets `tx_enable_pin`. On this
revision that warning is expected; see "Case B" below for how far you can tell
whether transmission is actually reaching the bus.

In `mode: listener`, declare one side with only `rx_pin`.

### Other boards

If your hardware is neither of the above, the three behaviours below are
selected independently per side, and can be combined. Not every board exposes
a direction line; without one, `mode: mitm` may not be able to drive the bus
at all, while `mode: listener` still works. See "Case B" below for how far the
per-side frame counters can tell you which situation you are in.

#### Case A — DIR / TX-enable pin present

Set `tx_enable_pin` on that side. Both DIR pins are parked LOW (receive) at
setup and never driven while idle. Before every transmit: DIR high, wait
`dir_setup` (default 10 µs), write, wait for the UART to finish shifting
the bytes out, wait `dir_hold` (default 0 µs), then DIR low again. Both are
tunable — see "Bus timing" below.

#### Case B — no DIR pin

Omit `tx_enable_pin` entirely. The component writes straight to the UART TX
line with no direction handling at all. This only works if your transceiver
can always drive the bus (or the bus is genuinely open-drain).

The per-side frame counters (see [Diagnostics](#diagnostics)) are what tell you
whether it does, and they only tell you half of it. In `mitm`,
`valid_frames_main` stuck at zero while `valid_frames_hmi` climbs means MAIN
and this component are not reaching each other — a dead write path towards MAIN
looks exactly like that, since MAIN only ever answers what it hears. The
opposite direction is invisible to the counters: the HMI polls on its own, so
`valid_frames_hmi` climbs whether or not what the component writes back reaches
it. The symptom there is on the HMI's own display, not in a counter.

#### Case C — one-wire mirror

Some transceiver boards pair both of a side's channels onto the *same* physical
bus wire, so during transmit the TX signal has to appear on both the TX and RX
pins, and during receive neither pin may be driven by the UART. Set
`one_wire_mirror: true` on that side to enable it.

It must be combined with `tx_enable_pin`, and is rejected without one: the
mirror only makes sense when something switches the transceiver's direction. A
board with no direction line is parked in receive and is driving those pins
itself, so the mirror would contend with it. Leave the mirror off unless you
know your board pairs its channels this way.

## Bus timing

Framing and line turnaround are governed by three timings. The defaults follow
the one known-good V5 relay implementation for this bus; they are exposed so
hardware this project has never seen can be tuned without rebuilding anything.
Leave them unset unless something is actually wrong.

| Key | Where | Default | What it does |
| --- | --- | --- | --- |
| `frame_silence` | `atlantic_v5:` | `4000us` | Idle time after which a partially received frame is closed and handed on. Raise it if long frames are being cut in half; lower it only if you know the bus is faster than this component assumes. Must be non-zero. |
| `dir_setup` | `hmi:` / `main:` | `10us` | `mitm`, Case A only. Delay between asserting DIR and starting to write. |
| `dir_hold` | `hmi:` / `main:` | `0us` | `mitm`, Case A only. How long DIR stays asserted after the last byte has shifted out. Raise it only if the far end is missing the tail of your frames — every microsecond here is time the transceiver is still driving the bus, which can clip the start of the reply. |

`dir_setup` and `dir_hold` are per side because the two sides can genuinely be
wired with different transceivers. They are rejected in `mode: listener`,
which never drives a line and so would silently ignore them.

```yaml
atlantic_v5:
  id: dhw
  mode: mitm
  frame_silence: 4000us
  hmi:
    uart_num: 1
    rx_pin: GPIO7
    tx_pin: GPIO8
    tx_enable_pin: GPIO10
    dir_setup: 10us
    dir_hold: 0us
  main:
    # ...
```

## Bad-CRC forwarding: `forward_bad_crc`

`mitm` only, default `false`, rejected in `mode: listener`.

By default a frame whose CRC fails is counted in `crc_errors` and **not**
relayed to the other side. A frame the far end is going to reject on CRC anyway
cannot help it, and dropping it keeps a miswired, unterminated or electrically
noisy input from being transmitted onto the opposite bus. On a disconnected
board a floating RX line will otherwise assemble and relay several random frames
per second — zero valid frames on a side alongside a climbing `crc_errors_*` and
`frames_relayed` is the signature.

Set it to `true` to relay bad-CRC frames anyway. That is worth trying if real
traffic stops getting through and you suspect this component's framing, rather
than the sender, is what the CRC is failing over — `frame_silence` closing long
frames early is the usual cause. The rewrite hook never touches a bad-CRC frame
either way, so it goes out exactly as received.

```yaml
atlantic_v5:
  id: dhw
  mode: mitm
  forward_bad_crc: false   # default
```

## Control (MITM only): `select: control_mode`

> **Before you use this.** Using `mitm` means opening a mains-powered
> appliance, cutting the wire between its two controllers, and putting your
> own electronics in the middle of it. Nobody has tested this on your unit.
> Expect that it will void your warranty, that your installer will not
> support it, and that a wiring mistake can damage the HMI, the MAIN board,
> or you. The component is written to fail safe — it forwards anything it
> doesn't fully understand, byte-for-byte — but that is a property of the
> software, not of your soldering. There is no warranty here either; see
> [License](#license). Power the unit down before touching anything, and if
> you are not comfortable working inside it, use `mode: listener`, which only
> ever reads.

```yaml
select:
  - platform: atlantic_v5
    control_mode:
      name: Operation mode
```

This component is willing to alter two frames in flight, and the selected
`control_mode` decides which of them, if any. The first is the
input-status frame (header `0164FF1403`), which reports the state of the
unit's two external inputs (I2, I1) — typically wired to photovoltaic /
smart-grid surplus contacts — plus a read-only heating-active status byte
that is always copied through untouched. The second is the temperatures frame
(header `0164FEB006`), of which only the water temperature can change, and only
in `force_temperature`. The first five options pick what the HMI is told the two
inputs are doing:

| Option | I2 | I1 | Effect |
|---|---|---|---|
| `passthrough` | – | – | frame forwarded unmodified; real contacts apply |
| `normal` | 0 | 0 | normal scheduled operation |
| `eager` | 0 | 1 | heat now if possible (PV-surplus semantics) |
| `off` | 1 | 0 | suppress heating |
| `boost` | 1 | 1 | maximum output |
| `force_temperature` | - | - | real contacts apply; the HMI is told the water is at least the Forced temperature (55 °C by default), see below |

The mode starts at `passthrough` after every restart of the ESP.

### `force_temperature`: hold off normal heating

In this mode the HMI receives the higher of the real water temperature and the Forced temperature, which is 55 °C unless you set it (see below). A tank that looks warm enough gives the HMI no reason to start normal heating. Once the water really is at the Forced temperature or above, the real value is passed on, so the HMI is never told the water is colder than it is ([ADR 0004](docs/adr/0004-hmi-never-told-water-is-colder.md)). The other five temperatures in the frame are never changed.

Home Assistant keeps showing the real temperature: `water_temperature` and the V40 sensors do not use the value sent to the HMI. The tank can get cold while this mode is active, and nothing here ends the mode for you, so watch `water_temperature` and return to `passthrough` when you want normal heating back.

An optional `number` sets the Forced temperature from Home Assistant, from 40 to 59 °C in steps of 0.1:

```yaml
number:
  - platform: atlantic_v5
    forced_temperature:
      name: Forced temperature
```

Set it at or above the setpoint on your panel, up to the maximum of 59 °C. A change applies from the next temperatures frame while `force_temperature` is active. In any other mode it has no effect on the bus, so you can set a value before you select the mode. The value is kept across a software restart (`esphome upload`, a crash), in the same volatile RAM block as the init-cadence values; after a power cycle it is back at 55 °C. Nothing is written to flash. The control mode itself is not kept: it is back at `passthrough` after every restart, so an unattended restart results in normal heating. The number needs `mode: mitm` and a `control_mode` select for the same hub, and is rejected at compile time without them. The mode also works without the number, always at 55 °C: a value kept from an earlier build that had the number is not used.

- **Untested on hardware.** The rewrite is covered by the host tests only. How a real HMI reacts to it has not been observed.
- **Heating may still start if the panel setpoint is above the Forced temperature.** The HMI then still sees water colder than its target. Keep the Forced temperature at or above the panel setpoint. With a setpoint above 59 °C that is not possible, so lower the setpoint or expect that heating may start.
- **Anti-legionella behaviour while forcing is unverified.** The Forced temperature is below the target of such a run (62 °C on this project's appliance, up to 70 °C reported), so the Forced temperature alone should not make a run look complete. Whether the HMI starts or completes a run normally in this mode is unknown. Do not rely on it.
- A run that is already in progress may not stop when you select this mode.

**Limitations, read before relying on this:**

- This only works in `mode: mitm`. In `mode: listener` the `control_mode` select
  and the `forced_temperature` number are rejected at compile time with an
  explicit error — there's no second UART to rewrite anything on.
- The rewrite only ever applies to these two frames, and only when the header,
  payload length, and CRC all match exactly; anything else is passed through
  byte-for-byte, unmodified, always (fail-safe by construction — a broken or
  misconfigured component degrades to a wire, never to a blocked bus).
- **The unit itself must be configured, via its own HMI menu, to actually
  consult these two external inputs (PV/smart-grid mode).** If it isn't, this
  component's rewrite is still accepted onto the bus but has *zero* physical
  effect — the unit simply ignores contacts it was never told to look at.
  There is no known way to query that configuration state from the bus, so
  this component cannot detect or warn about it. `force_temperature` does not
  use these inputs, so this point does not apply to it.

## Link blackout (MITM only): `switch: link_blackout`

The HMI replays its full initialisation burst — firmware version, serial
number, controller and HMI model, setpoint bounds — when it loses MAIN and gets
it back. That burst is the only time those six headers are ever sent, so without
provoking it there is no way to see them on a bus that is already running.
This switch provokes it from the relay, so `esphome logs` is already attached
and the capture carries per-side attribution.

```yaml
switch:
  - platform: atlantic_v5
    link_blackout:
      name: Link blackout
      direction: main_to_hmi   # or hmi_to_main, both
      duration: 15s            # max 120s
```

While it is on, `Relay` drops forwarded frames in `direction` and writes
nothing to the far side. The UARTs and the transceivers are untouched, so a
blackout is electrically inert — it is a decision not to forward, nothing
more. Framing, bus capture and frame capture all carry on, which is the point:
the frames that were *not* forwarded are the evidence you came for.

- **Compile-time opt-in.** Omit the block and the drop path is not compiled
  into the binary at all; there is no runtime way to reach it. The component
  only defines `ATLANTIC_V5_LINK_BLACKOUT` when this entity is configured.
- **It releases itself, on the relay task's own clock.** Nothing on the main
  loop, WiFi or the API is involved, so an API disconnect or a wedged main
  loop cannot leave the control link cut. Turning the switch off early works
  too, but it is not what makes this safe.
- **Never restored across a reboot**; `restore_mode` is rejected.
- **`main_to_hmi` is the default even though `both` is what was actually
  observed to provoke the burst** (by unplugging the passthrough jumper, which
  cuts both directions). With `main_to_hmi`, MAIN keeps receiving the HMI's
  requests and answering them, so MAIN never experiences a loss and the
  disturbance to a live appliance is as small as it can be. This may simply
  fail to provoke the HMI — if the first session produces no burst, try `both`
  before suspecting the code.
- **A warm re-init is not a cold power-up.** It may omit writes a cold boot
  carries, so a header absent from a provoked burst is not proven absent from
  a real one.
- This is the only feature here that deliberately degrades a live appliance.
  Run the first sessions with the tank not actively heating, and treat an
  unexpected MAIN fault state as a reason to stop rather than to retry with a
  longer blackout.
- Rejected at compile time in `mode: listener`: there is nothing to stop
  forwarding in a passive tap.

**A capture made this way will contain the serial number and the controller
and HMI model strings.** No committed capture has needed anonymising so far
only because none of them contains an init burst. Scan the hex column for runs
of four or more printable ASCII bytes before committing one.

## Init-cadence values across a restart

Nine entities — `controller_firmware_version`, `appliance_serial`,
`product_code`, `power_board_version`, `controller_model`,
`hmi_firmware_version`, `hmi_model`, `setpoint_min` and `setpoint_max` — are
stated once during the HMI's initialisation burst and never repeated. An
`esphome upload` reboots the ESP faster than the HMI notices MAIN going away,
so the burst is not replayed and those entities would otherwise read `unknown`
until the appliance itself is next power-cycled — potentially months.

They are therefore kept in a block of uninitialised RAM that the C runtime does
not clear, and republished at startup. There is nothing to configure and
nothing to turn on. An observation that merely confirms a restored value
publishes nothing, so `force_update` has no effect on `setpoint_min` /
`setpoint_max`.

- **A live decode always wins.** A restored value is a cache of a past
  observation, never a reading. Any observation of one of these headers
  overwrites what was retained, in both modes.
- **It is deliberately not written to flash.** The block is volatile RAM,
  never NVS and never `restore_value`. The one way a retained value could be
  wrong is if the ESP was off while the appliance re-initialised, and the
  block being lost along with the power is what is meant to rule that out — so
  moving it to flash would remove the very thing that makes retention safe.
  That the block really does go when the power does was observed once, on one
  board, with the power off for ten seconds; it is not an ESP-IDF guarantee.
  [ADR 0003](docs/adr/0003-init-cadence-values-retained-in-volatile-ram.md)
  records exactly what was measured.
- **Two values you set yourself share the block**: the [cold water temperature](#v40-and-hot-water-available) and the [Forced temperature](#force_temperature-hold-off-normal-heating). Each is kept only once you have set it.
- **Diagnostic counters and `connected` are not retained.** The counters
  describe one boot and start from zero; `connected` keeps reflecting only the
  live staleness gate. A populated serial number next to a disconnected state
  is the correct picture, not a contradiction.
- **The staleness gate does not blank them.** Every other numeric sensor is
  published as `NAN` when MAIN goes quiet; these are not, because a dead link
  does not make the appliance's serial or its setpoint bounds unknown.
- **A crash loop leaves the ESP down and still holding its values**, since a
  panic retains the block too. In `mitm` that should largely self-heal: a
  crash-looping relay looks to the HMI much like MAIN disappearing, so the
  burst is expected on recovery — not something that has been tried here. In
  `listener` there is no such feedback at all, and the values stay as they
  were until the appliance next initialises.

## V40 and hot water available

Three optional sensors estimate how much usable hot water the tank holds. The
tank is treated as uniformly at the measured temperature.

```yaml
atlantic_v5:
  tank_volume: 200 # litres, from the rating plate

sensor:
  - platform: atlantic_v5
    v40_water_available: { name: V40 water available }
    v40_water_capacity: { name: V40 water capacity }
    hot_water_available: { name: Hot water available }
```

With $T_w$ = `water_temperature`, $T_{setmax}$ = `setpoint_max`, $V_{tank}$ =
`tank_volume` and $T_c$ the cold water temperature (15 °C unless set, below):

$$V_{40} = \begin{cases} 0 & T_w \le 40 \\ V_{tank} \cdot \frac{T_w - T_c}{40 - T_c} & T_w > 40 \end{cases}$$

$$V_{40,cap} = V_{tank} \cdot \frac{T_{setmax} - T_c}{40 - T_c}$$

$$\text{hot water available} = 100 \cdot \frac{V_{40}}{V_{40,cap}}\ \%$$

- Reference check: 200 L, 15 °C cold water and a `setpoint_max` of 62 °C give
  a capacity of 376 L, which matches the Cozytouch cloud's `v40_water_capacity`
  for this appliance.
- `hot_water_available` is not capped at 100 %: an anti-legionella cycle (62 °C
  on this project's appliance, up to 70 °C reported) can take it above that. At
  70 °C the same tank reads about 117 %. It is never below 0 %.
- `tank_volume` is required if any of the three sensors is configured.
- An optional `number` sets $T_c$ (0–30 °C, step 0.1) from Home Assistant; the
  three sensors recompute immediately. It starts at 15 °C and keeps the value
  you set across a software restart (`esphome upload`, a crash), in the same
  volatile RAM block as the init-cadence values; after a power cycle it is back
  at 15 °C. Nothing is written to flash. It only affects this calculation,
  never the relay, and works in both modes:

  ```yaml
  number:
    - platform: atlantic_v5
      cold_water_temperature: { name: Cold water temperature }
  ```
- `v40_water_available` is unknown until `water_temperature` has been seen;
  `v40_water_capacity` and `hot_water_available` need `setpoint_max` too (which
  is [retained across a restart](#init-cadence-values-across-a-restart)).
- When MAIN goes quiet, `v40_water_available` and `hot_water_available` go
  unknown like the other live sensors; `v40_water_capacity` does not, since
  none of its inputs is a live reading.
- Works the same in `listener` and `mitm` mode and never touches the relay.

## Diagnostics

All of the following are off by default (nothing is registered unless you add
it under the corresponding platform) and marked `entity_category: diagnostic`
so they don't clutter a default dashboard:

```yaml
sensor:
  - platform: atlantic_v5
    # listener only — one wire, one assembler:
    valid_frames: {name: Valid frames}
    crc_errors: {name: CRC errors}
    dropped_bytes: {name: Dropped bytes}
    # mitm only — one assembler per side, reported separately:
    valid_frames_hmi: {name: Valid frames HMI}
    crc_errors_hmi: {name: CRC errors HMI}
    dropped_bytes_hmi: {name: Dropped bytes HMI}
    valid_frames_main: {name: Valid frames MAIN}
    crc_errors_main: {name: CRC errors MAIN}
    dropped_bytes_main: {name: Dropped bytes MAIN}
    # both modes:
    unknown_frames: {name: Unknown frames}
    # mitm-only (stay at 0 in listener mode):
    frames_relayed: {name: Frames relayed}
    rewrites_applied: {name: Rewrites applied}
    queue_overflows: {name: Queue overflows}
    relay_latency_max_us: {name: Relay latency max}
    relay_latency_avg_us: {name: Relay latency avg}
    task_stack_free: {name: Relay task stack free}

binary_sensor:
  - platform: atlantic_v5
    connected: {name: Connected}
```

`connected` reports whether the appliance is still talking, in both modes. It
reads off until the first valid frame arrives, on while frames keep coming,
and off again once the bus has been quiet for longer than `timeout` (the
`atlantic_v5:` option, default `60s`) — the same moment the component raises
its "no data from MAIN" status warning and republishes every numeric sensor as
unknown. Quiet means quiet *from MAIN specifically*: a chatty HMI talking to a
dead controller still reads off. It is the one entity to bind an automation or
an availability template to; the warning and the wall of unknowns are the same
fact in a form only a human can read.

The three framing counters come in two sets, and exactly one set is valid per
mode — adding the other is a config error naming its replacement, because an
unpublished framing counter would sit at zero forever and a framing counter at
zero means "this side is dead". `mode: listener` taps a single wire and uses
`valid_frames`/`crc_errors`/`dropped_bytes`. `mode: mitm` sits between two wires
and publishes `*_hmi` and `*_main` separately; they are never summed, because a
sum cannot tell "both sides healthy" from "one side unplugged, the other
floating" — the most common wiring fault.

Read them together, per side: `valid_frames` at zero means that side is
delivering nothing usable, and `dropped_bytes` then says which fault it is —
climbing means bytes are arriving but never frame (floating or miswired line,
wrong baud), staying at zero means nothing is arriving at all (unplugged, wrong
`rx_pin`). `crc_errors` against `valid_frames` is the noise ratio on a side that
is otherwise working.

If you are coming from an earlier version: `frames_ok` counted CRC failures too
and is replaced by `valid_frames` (or its per-side variants in `mitm`), and
`resyncs` is gone — it was a near-duplicate of `dropped_bytes` under a
misleading name.

`unknown_frames` counts frames whose header appears in
neither table of [`docs/protocol.md`](docs/protocol.md)'s message catalogue —
traffic this component has never seen before (still forwarded/logged, never
decoded). Headers in the catalogue's *Unmapped messages* table are known,
routine traffic with no established meaning; they are not counted here and
are not reported anywhere, so a healthy bus leaves `unknown_frames` at 0.

`relay_latency_max_us` and `relay_latency_avg_us` measure last byte in to
write *complete*, so they include the frame's own time on the wire: at 38400
8N1 that is 1.8 ms for a 7-byte frame and 5.2 ms for the longest ones this
appliance sends. A few milliseconds is therefore the wire, not the relay —
only the part above the frame's transmit time is overhead. Both reset every
time they are published, so each reading covers only the interval since the
last one.

## Capture

Four independent debug streams, all off by default, all logged at `DEBUG`
level under their own logger tag:

```yaml
atlantic_v5:
  capture:
    bus: false        # raw bytes, pre-assembly
    mapped: false     # CRC-valid frames whose header has a known meaning
    unmapped: false   # CRC-valid frames whose header is known but meaningless
    unknown: false    # CRC-valid frames whose header isn't in the catalogue
```

The booleans are the gate and the tags are the filter. A category that is off
costs one branch per frame — nothing is formatted and no catalogue lookup
happens — so leaving them off on a live bus is free. On a running device you
can silence or restore one stream with the logger's `logger.set_level` action
without a reflash.

`bus` and the other three solve two different problems and are easy to
confuse:

- **Bus capture** (`capture: { bus: true }`) is raw, *pre-assembly*
  byte+timestamp logging, meant for harvesting `test/captures/*.csv` fixtures
  from your own hardware. It logs `BUSCAP,<t_us>,<channel>,<hex>` lines under
  the `atlantic_v5.capture.bus` tag — see `test/captures/README.md` for the
  converter script that turns those log lines into a canonical capture file.
- **Frame capture** (`mapped`, `unmapped`, `unknown`) is post-assembly,
  post-CRC-check hex logging of already-framed frames, for live debugging of a
  specific header you're trying to understand. Each category logs
  `<channel> <hex>` — the whole frame, header through CRC — under
  `atlantic_v5.capture.mapped`, `.unmapped` or `.unknown`, and publishes no
  entity, so it costs nothing in Home Assistant state churn.

Splitting frame capture by category is the point: `unknown: true` alone shows
you traffic this component has never seen, without the routine polling chatter
that `mapped: true` would bury it under.

A frame is classified by its header key alone. A mapped frame the decoder then
rejects — a payload shorter than the catalogue says — still logs as `mapped`:
the capture log says what the frame *is*, the diagnostic counters say what
happened to it. There is no category for CRC-failed frames; those are covered
by the CRC error counters and by `bus`.

In `mitm`, a rewritten frame is captured as it went out on the wire, not as
the entities report it (which is what MAIN said — see ADR 0002).

Nothing is throttled, so on a live bus `mapped: true` is a lot of output.
Leave it off unless you are watching.

## Open protocol questions

These are open because they need a live unit to answer, not because the
answer is hard. If you have hardware and can help close one, please do:

1. What is MAIN's actual response deadline after an HMI request? Partly
   settled as a *margin*: across the five committed dual-bus captures MAIN
   never begins answering sooner than 3.75 ms after the request's last byte,
   with the relay already in circuit, so the relay's microsecond-scale latency
   has orders of magnitude of headroom. What is still unmeasured is the HMI's
   timeout for a single missed answer — see `docs/protocol.md` for the
   distribution and the caveats.
2. Are `setpoint_min` / `setpoint_max` really the ends of the user-adjustable
   range rather than the setpoint itself? See `docs/protocol.md`, *Setpoint
   bounds*, for the evidence and the one experiment that settles it.
3. Do the six cycle counters (`cycle_1`..`cycle_6`) map to compressor, fan,
   defrost, electric element, and so on?
4. Is header `0165152301` the tank volume in litres?
5. What does the HMI do if a frame arrives with a valid CRC but content it
   didn't expect? This determines how much rewrite freedom actually exists
   beyond the two frames this component touches today.

## Non-goals

- Writing any parameter other than the input-status frame's I2/I1 bits and the
  water temperature reported to the HMI. The write protocol for setpoint, mode, or anything else is not
  known, and a malformed write is a real risk to the appliance.
- Older, pre-V5 protocol variants.
- MQTT discovery — ESPHome's native API (and its own MQTT bridge, if you use
  one) already cover that.
- Automatic mode detection; `mode:` is a fixed, explicit YAML choice.

## Hardware-only acceptance

The decode, framing and relay core is verified against recorded bus captures
and the host test suite. The ESPHome glue around it (entities, setup, restoring
retained values) has no host tests; for that, CI only checks that it compiles.
These cannot be proven without hardware, and remain open until someone runs them:

- **The revision-1.0 board, at all.** Every hardware session so far has used a
  revision-2.0 board. Its revision-1.0 counterpart differs in exactly the area
  nothing else here can check — how the transmit path reaches the wire — so
  neither its wiring section nor Case B has been confirmed against a board.
- **The `force_temperature` control mode.** With the tank cold enough to start heating, select it: the HMI should show the Forced temperature, `water_temperature` the real one, and no run should start. Back in `passthrough`, heating should start.
- **Restoring the Forced temperature after a software restart.** Set the number to something other than 55 °C and restart without cutting the power: the number should show the same value again, and the HMI should receive it once `force_temperature` is selected.

## Building and testing

```sh
uv sync                                    # esphome + Python deps into .venv
uv run esphome compile example/listener.yaml
uv run esphome compile example/mitm.yaml

cd test/host
cmake -S . -B build && cmake --build build
ctest --test-dir build --output-on-failure
```

The host test suite (`test_crc`, `test_assembler`, `test_decoder`,
`test_relay`, `test_listener`, `test_replay_golden`) needs no ESP-IDF
toolchain at all — it's the primary verification mechanism for the decode and
relay logic, which is deliberately written to compile on a host with no ESP or
ESPHome headers so it can be tested without hardware.

## License

[Apache License 2.0](LICENSE) — the same license as AquaMQTT, so code can move
between the two projects in either direction.

Note that ESPHome's own C++ runtime is GPLv3 (its Python tooling is MIT), so
any firmware you build that combines this component with ESPHome is GPLv3 as a
whole. The sources in this repository remain Apache-2.0.
