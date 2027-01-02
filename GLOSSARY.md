# Atlantic V5 Bus Component

Domain model for the ESPHome external component that decodes, and optionally relays, the V5 serial bus between a heat pump's HMI panel and its MAIN controller.

## Language

**Frame**:
One complete bus message, 7 to 29 bytes, terminated by a CRC-16/MODBUS checksum.
_Avoid_: packet, message

**Valid frame**:
A Frame the assembler closed whose CRC checked out. A Frame can be closed and still be invalid (MITM forwards those anyway, fail-safe); only valid Frames are decoded, and a Side delivering zero of them is broken.
_Avoid_: frame OK, good frame

**Header key**:
The first 5 bytes of a Frame as a big-endian `uint64_t`; the dispatch key used for decoding and for matching the rewrite targets.

**Mapped frame**:
A Frame whose header key appears in the message catalogue with an established meaning, so entities are derived from it. The bulk of routine traffic.
_Avoid_: known frame, decoded frame (a mapped frame the decoder then rejects is still mapped)

**Unmapped frame**:
A Frame whose header key appears in the message catalogue but has no established meaning, so no entity is derived from it. Expected, routine traffic.
_Avoid_: unknown frame

**Unknown frame**:
A Frame whose header key is absent from the message catalogue entirely — traffic we have never seen before. The only kind that warrants operator attention.
_Avoid_: unmapped frame, undecoded frame

**Channel**:
Which party a byte stream or Frame came from: `HMI`, `MAIN`, or `BUS` (single-wire listener capture, where direction isn't separable at the wire).

**Side**:
`Channel` narrowed to `{HMI, MAIN}` — the two physical `BusIo` instances that exist in MITM mode. `BUS` is never a Side.

**Origin**:
The message catalogue's data-flow property: `M` (payload is MAIN's response) or `H` (payload is HMI's write). A property of a frame's data, not of the wire.
_Avoid_: Dir, direction (ambiguous with LineMode)

**LineMode**:
A transport-layer Side's current pin-drive state, `RX` or `TX`.
_Avoid_: Dir, direction (ambiguous with Origin)

**DIR / TX-enable**:
The physical GPIO that switches a transceiver between transmit and receive. Distinct from LineMode (the software-tracked drive state) and Origin (the catalogue's data-flow column). Its two timings, `dir_setup` (assert-to-first-byte) and `dir_hold` (last-byte-to-deassert), are per Side because the two sides can be wired with different transceivers.

**Silence backstop** (`frame_silence`):
The idle time after which a partially received Frame is closed and handed on regardless of length rules. A property of the protocol, so one value governs every FrameAssembler in both modes.
_Avoid_: timeout (that is the MAIN-quiet staleness gate)

**Echo drain**:
The window after a write to a Side during which bytes arriving back on that same Side are our own transceiver's echo, and are discarded rather than framed. MITM only, and not configurable: `flush_input()` after each write already removes the echo, so this is only a backstop for a byte that lands after that flush.

**Controllable entity**:
An entity whose ESPHome-side action writes into shared runtime state read by the relay task. Three of them: the `select` control-mode entity and the `number` Forced temperature entity, which write into RelayPolicy, and the `switch` link-blackout entity, which writes into Relay.
_Avoid_: writable entity

**Read-only entity**:
An entity that only ever receives `publish_state()` from the hub and never writes back into runtime state (sensor, binary_sensor, text_sensor).

**Init-cadence entity**:
A Read-only entity derived solely from a header the message catalogue marks cadence `init` — stated once during the HMI's initialisation burst and never repeated. The seven identity strings and the two setpoint bounds; [ADR 0003](docs/adr/0003-init-cadence-values-retained-in-volatile-ram.md) covers why they are carried across a software restart, and why never across a power cycle.
_Avoid_: identity entity, static entity, nameplate value

**RelayPolicy** / **Rewrite**:
The only code path allowed to alter bus bytes in flight. Applies solely to two frames, at most one of them in any control mode: the input-status frame (header `0x0164FF1403`), and the water temperature in the temperatures frame (header `0x0164FEB006`), per the control surface described in [`docs/protocol.md`](docs/protocol.md).

**Link blackout**:
A deliberate, time-bounded suppression of frame forwarding in one or both directions, used to make the HMI believe it has lost MAIN so that it replays its initialisation burst on reconnection. Distinct from a Rewrite, which alters bytes: a blackout forwards nothing at all. An axis of its own, independent of control mode. MITM only — a passive tap forwards nothing to begin with.
_Avoid_: disconnect, relay off (both suggest the transport is torn down; the UARTs and transceivers are untouched)

**Observed input**:
The state of the appliance's physical I1/I2 contacts, as MAIN reports it on the bus. What the input entities publish in every mode: a Rewrite never changes what they report.
_Avoid_: input state (ambiguous with effective input)

**Effective input**:
The I1/I2 values MAIN actually acts on — equal to the observed input under passthrough and `force_temperature`, and to the Rewrite's substituted values otherwise. Deliberately not an entity: it is already implied by the control-mode entity.

**Forced temperature**:
The user-set floor for the water temperature reported to the HMI while the control mode is `force_temperature`. 40 to 59 °C, 55 °C by default.
_Avoid_: temperature override, fake temperature

**Reported temperature**:
The water temperature the HMI receives: the higher of the real temperature and the Forced temperature in `force_temperature`, the real one in every other mode. Deliberately not an entity; `water_temperature` always shows the real temperature.

**Cold water temperature**:
The temperature of the mains water entering the tank, supplied by the user. Not on the bus.
_Avoid_: inlet temperature, inlet water temperature (the bus's "air inlet" is the heat pump's air intake)

**V40**:
The volume of 40 °C water obtainable by mixing tank water with cold water, treating the tank as uniformly at the measured water temperature. Zero when the tank is at or below 40 °C.
_Avoid_: hot water volume, remaining water

**V40 capacity**:
The V40 of a tank at `setpoint_max`. Fixed by tank volume, `setpoint_max` and cold water temperature, not by the current water temperature.
_Avoid_: maximum V40

**Hot water available**:
V40 as a percentage of V40 capacity. Exceeds 100 % when the tank is above `setpoint_max`, as during an anti-legionella cycle; never below 0 %.
_Avoid_: state of charge, hot water level

**User-supplied parameter**:
An entity whose value the user sets and the hub only uses in its own calculations — it never reaches the relay task, so it is not a Controllable entity. One so far: cold water temperature.
_Avoid_: setting, config entity

**Bus capture** (`capture: { bus: true }`):
Raw, pre-assembly byte+timestamp logging, used to harvest real `test/captures/*.csv` files from a user's own hardware. Runs upstream of the FrameAssembler; needs no decode logic.
_Avoid_: raw frame dump, capture log

**Frame capture** (`capture: { mapped|unmapped|unknown: true }`):
Post-assembly, post-CRC-check hex logging of already-framed frames to the ESPHome log, for live debugging. Gated per catalogue category, each category under its own `atlantic_v5.capture.<category>` tag. Publishes no entity. Distinct from bus capture, which is pre-assembly and produces test fixtures, not debug output.
_Avoid_: frame log, raw frame log

**Temperature publish step**:
The fixed 0.1 °C step at which every temperature entity publishes. A temperature is published only once it differs from the last published value by at least one step, and is published rounded to the step grid. Finer movement on the bus (0.01 °C) is not published.
_Avoid_: resolution, granularity
