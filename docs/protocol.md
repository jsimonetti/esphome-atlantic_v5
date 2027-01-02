# The Atlantic V5 bus protocol

This is the authoritative description of the serial protocol spoken between the
HMI control panel and the MAIN controller board of an Atlantic Explorer V5 class
domestic hot water heat pump, and of OEM-rebadged equivalents.

It is reverse-engineered from bus captures, not from vendor documentation.
Everything here is observation. Fields marked unknown are unknown — do not invent
semantics for them.

**Corroboration.** The frame layout, CRC, codecs, message catalogue and control
surface below were independently cross-checked against
[wowtor's V5 support fork of AquaMQTT](https://github.com/tspopp/AquaMQTT/pull/127)
(`AquaMQTT/src/mode/v5/`, including its own `PROTOCOL.md`), which was developed
separately against real Explorer V5 hardware. Every field the two descriptions
have in common agrees. Where this document is more complete, it is noted in the
catalogue.

## Physical and link layer

- Single-wire, half-duplex serial bus between HMI and MAIN.
- **38400 baud, 8 data bits, no parity, 1 stop bit.**
- One byte = 10 bit times = **260.4 µs**.
- Idle line is high. Frames are bursts of back-to-back bytes; the inter-frame gap
  is large compared to the inter-byte gap.
- Longest frame observed is **29 bytes** (5 header + 1 length + 22 payload +
  2 CRC). Size buffers at 32.
- Practical framing silence threshold: **4 ms** (~15 byte times). A backstop
  only; primary framing is length-driven.

## Transaction model

Strict request/response. HMI is master.

1. HMI initiates every transaction.
2. Two transaction types, encoded in header byte 1:
   - `0x64` **READ** — HMI sends a header with no payload; MAIN replies with the
     same header plus a payload.
   - `0x65` **WRITE** — HMI sends a header plus a payload; MAIN acknowledges with
     the header and no payload.
3. On power-up, HMI runs an initialisation burst exchanging versions, serial
   numbers, model identifiers and configuration values.
4. After initialisation, HMI polls at roughly a **one-second** cadence.

### Losing and regaining MAIN

The HMI replays its initialisation burst when MAIN disappears and comes back.
Established directly, by unplugging and replugging the passthrough jumper with
the tap in `mode: listener`; `test/captures/real_single_bus_version_poll.csv`
is the committed corroboration, four consecutive `0x0165000301` writes carrying
`"2.7.3"` with nothing acknowledging them.

`test/captures/real_dual_bus_link_blackout.csv` records the whole arc on one
appliance, provoked with the `link_blackout` switch (README, *Link blackout*):
15 s with MAIN → HMI forwarding severed, then the recovery. What it shows,
timestamps relative to that file:

1. **One missed answer costs ~470 ms.** The first request the HMI did not get an
   answer to (`0x0164FEF103`, t=0.590) was repeated at t=1.060. That is the
   HMI's timeout for a single missed answer, and it is the same ~470 ms as the
   "MAIN is gone" cadence above — one timer, not two. Across the 23 retry
   intervals in the file it lands between 469.4 and 469.9 ms.
2. **Three attempts, then move on.** Each of `0x0164FEF103`, `0x0165FF0101`,
   `0x0165FF0301`, `0x0164FF1403`, `0x016421B601`, `0x016516B301`,
   `0x0164FDED01` and `0x0164FEB006` was tried exactly three times on that
   cadence before the HMI went to the next header in its round. It never
   stalled and never shortened the round.
3. **A failed round starts the initialisation handshake.** Having run out of
   headers the HMI sent `0x0165000A01` (HMI model) three times, then
   `0x0165000301` (HMI version) on the same cadence *without* a three-attempt
   limit — six attempts here, cut short only by the blackout being released. So
   it takes a whole failed round, about 15 s on this appliance, before the HMI
   concludes MAIN is gone.
4. **Recovery is immediate and complete.** The first acknowledgement to get
   through (t=15.666) was followed 34 ms later by the full burst: 22 headers
   that occur nowhere else, at the same ~30 ms spacing as ordinary polling,
   finished within 700 ms, after which normal polling resumed with no further
   disturbance.

A warm re-init may still differ from a cold power-up, and this is one appliance
and one blackout. One guess in an earlier version of this document is
contradicted by it: `0x016414B701` is not something the HMI pushes, it is a
**read** — the HMI requests it and MAIN answers (`1388` = 50.00 °C), on the
same footing as the version and model fields around it. It is also not the
user's setpoint; see *Setpoint bounds* below.

This yields the channel-attribution rule that drives frame assembly:

| Channel | Byte 1 = `0x64` | Byte 1 = `0x65` |
|---|---|---|
| HMI side | request, **no payload**, 7 bytes | write, **has payload** |
| MAIN side | response, **has payload** | acknowledgement, **no payload**, 7 bytes |

A 7-byte frame is therefore complete if and only if (channel = HMI and byte 1 =
`0x64`) or (channel = MAIN and byte 1 = `0x65`). Anything else with 7 bytes
buffered is an incomplete payload frame.

## Frame layout

```
offset  size  field
0       1     start byte, always 0x01
1       1     transaction type: 0x64 READ, 0x65 WRITE
2..3    2     parameter / command, big endian
4       1     subfunction
--- header ends, 5 bytes ---
5       1     payload length N        (present only on payload frames)
6..5+N  N     payload
last-2  2     CRC-16, little endian
```

Derived lengths: payload-less frame is `5 + 2 = 7` bytes; payload frame is
`5 + 1 + N + 2` bytes.

The 5 header bytes are treated as a single 40-bit **header key**, built
big-endian (`key = key << 8 | byte[i]` for i in 0..4) and used as the dispatch
key. Example: `0x0164FEB006`.

## CRC

- **CRC-16/MODBUS.** Polynomial 0x8005 reflected (0xA001), init 0xFFFF, reflect
  in and out, no final xor.
- Computed over all bytes from offset 0 up to but excluding the two CRC bytes.
- Stored **little endian**: `crc_lo` at `len-2`, `crc_hi` at `len-1`.

29 bytes at 8 iterations per byte is ~232 shift-xor steps — a few microseconds on
an ESP32. A bitwise implementation is sufficient; no table and no library needed.

## Framing rules

### Dual-bus (MITM), per channel

Maintain a buffer and a last-byte timestamp per channel. A frame is complete when:

1. `len == 1` and `buf[0] != 0x01` → invalid, discard immediately, resync.
2. `len == 2` and `buf[1]` is neither `0x64` nor `0x65` → invalid, discard, resync.
3. `len < 7` → incomplete.
4. `len == 7` → complete if the channel/direction rule above says this is a
   payload-less frame; otherwise incomplete.
5. `len >= 7` and payload frame → complete when `len >= 5 + 3 + buf[5]`.
6. Backstop: if `now - last_byte >= 4 ms` and the buffer is non-empty, close the
   frame regardless and validate.

Then verify the CRC. Valid → hand to the rewrite hook and forward. Invalid →
**forward the raw bytes unchanged** (fail safe), count the error, and do not
decode. A relay that drops malformed frames instead of forwarding them will eat
real traffic between the panel and the appliance on every misframe.

### Single-bus (listener)

There is no channel information; both directions arrive interleaved on one wire.
Use speculative CRC:

1. Same magic-byte checks as above for bytes 0 and 1.
2. At `len == 7`, test the CRC. If it matches, accept as a payload-less frame.
3. Otherwise read `N = buf[5]`, reject if `5 + 3 + N > 32`, and wait for
   `5 + 3 + N` bytes, then test the CRC.
4. On CRC failure, drop the whole buffer and resync from the next `0x01`.

The false-positive probability for step 2 is ~1 in 65536 per payload frame; at a
few frames per second that is one misframe every few hours in the worst case, and
it self-corrects on the next frame. It should be counted separately so that the
ambiguity is visible rather than silently treated as certainty.

## Payload codecs

| Codec | Encoding | Decode |
|---|---|---|
| `temp` | int16 big endian, hundredths of a degree Celsius | `(int16_t)(b[0]<<8 \| b[1]) / 100.0f` |
| `u32` | uint32 big endian | `b[0]<<24 \| b[1]<<16 \| b[2]<<8 \| b[3]` |
| `u16` | uint16 big endian | as above, 2 bytes |
| `bool` | single byte, 0 or 1 | `b[0] != 0` |
| `text` | fixed-width ASCII, NUL-terminated, zero-padded | copy until NUL; reject if the last payload byte is not `0x00` |
| `minmax` | `00 <min:int16> <max:int16>`, 5 bytes | byte 0 must be `0x00`, else reject; then two `temp` values |
| `cycle` | three uint32 BE: `secs_in_state0`, `secs_in_state1`, `cycle_count` | see below |

**Cycle triplet semantics.** Each of the six cycle frames tracks a two-state
process. In state 0 (running), field 1 counts seconds and field 2 is zero. In
state 1 (idle), field 2 counts seconds and field 1 is zero. On entering state 0,
field 3 increments. Therefore `active = (secs_in_state0 > 0)` and
`count = field3`.

The decoder first implemented the opposite polarity (`secs_in_state1 > 0`),
which labelled an idle machine six-for-six active: in
`real_single_bus_idle_polling.csv` all six frames report field 1 = 0 and
field 2 ticking up while `0x0164FF1403` reported `heating active = 0`. The
2026-10-02 sessions show every cycle leaving state 1 and beginning to count
state 0 at the moment something started running, with field 3 incrementing on
entering state 0.

That is two sessions on one appliance, and no firmware documentation. It is the
best-supported reading, not a confirmed one — what makes it more than a guess is
that the state changes line up with independently metered power steps rather
than only with other bus traffic.

**What each cycle may count.** Hypotheses from the run spans in the 09:24–09:52
session, which is covered by the four `real_dual_bus_*` captures other than
`idle_polling`. One activation on one appliance — treat the Subsystem column as
a label to test, not as established meaning.

| Cycle | Header | Ran | Candidate subsystem | Basis |
|---|---|---|---|---|
| 3 | `0x0164FEE803` | 09:29:02.6 → 09:52:14.1 | the demand period as a whole | first to start, last to stop; no independent corroboration |
| 2 | `0x0164FEE503` | 09:30:10.8 → 09:52:05.6 | compressor | starts with `0x0165FEF901` → `64` and `heating active`; ~500 W, since corroborated by a later run that had the compressor on and the element off |
| 1 | `0x0164FEE203` | 09:31:23.7 → 09:52:05.5 | electric element | strongest of the five: starts 0.7 s after `0x0165FEF701` → `64`, no other bus value changed for 40 s either side, and a metered +1200 W step followed. A `boost` select had been applied shortly before, but see below — it is not what drove it |
| 6 | `0x0164FEF103` | two bursts, ~9 s each | a start-up / shut-down transient | concurrent with `0x0165FF0101` = `FFFFFFFF64`; what it physically is, unknown |
| 4, 5 | `0x0164FEEB03`, `0x0164FEEE03` | never | — | idle through a full heating cycle; no hypothesis |

The power figures come from a household meter, not from the bus: a +1200 W step
when cycle 1 started, and a ~1700 W drop when cycles 1 and 2 stopped together,
which is *consistent with* 1200 W of element plus ~500 W of compressor.

A later session supplies the missing control for that subtraction rather than
undermining it. `boost` was selected from idle, `0x0165FEF701` stayed `00` for
the whole 9-minute run, and metered power never exceeded ~500 W: a run with the
compressor on and no element, which is the ~500 W figure the decomposition had
assumed without ever observing. Three observations now agree —
`0x0165FEF701` → `64` with +1200 W, `64` → `00` with the ~1700 W drop, and a
run that never left `00` and never passed ~500 W. `0x0165FEF701` tracking the
electric element is the reading the meter supports in both directions.

What that session refutes is a narrower claim: `boost` was asserted and the
element did not start, so `boost` does not drive `0x0165FEF701`. What gates the
element is still unknown.

The caveats that remain are about reach, not about the correlation: one
appliance, one household meter reading deltas rather than a per-circuit
measurement, and the 1700 read approximately.

**Text field widths are documented, not enforced.** The `Len` column below
records the width every observed firmware uses, but the decoder validates a
`text` payload structurally — it must fit the frame as actually received and
end in `0x00` — rather than requiring that exact width. A firmware revision
with a different width still publishes its value. Every other codec reads fixed
offsets, so those widths *are* enforced exactly; a disagreement there rejects
the frame and publishes nothing.

Always validate a payload before decoding it: against the header's expected
length for every fixed-offset codec, structurally for `text` as described above.
The length byte is a raw wire value, so in both cases the frame must also
actually carry the bytes it claims — the silence backstop can close a frame
early, and a codec reading past what arrived would publish buffer contents as
fact. Never decode a frame whose CRC failed.

## Message catalogue

The `Origin` column is a data-flow property of the frame: `M` means the payload
travels from MAIN to HMI (header byte 1 = `0x64`, read response); `H` means the
payload travels from HMI to MAIN (byte 1 = `0x65`, write).

### Mapped messages

Headers with an established meaning.

| Header key | Origin | Cadence | Len | Codec | Meaning |
|---|---|---|---|---|---|
| `0x0164006401` | M | init | 17 | text | firmware version (e.g. "2.9") |
| `0x0164006501` | M | init | 13 | text | product / article code — see *Identifiers* |
| `0x0164006601` | M | init | 16 | text | serial number — the appliance's, see *Identifiers* |
| `0x0164006701` | M | init | 17 | text | power board version |
| `0x0164006E01` | M | init | 13 | text | controller model — *assumed, see below* |
| `0x016414B701` | M | init | 2 | temp | lowest setpoint the HMI will let the user dial — *assumed, see below* |
| `0x0164158301` | M | init | 2 | temp | highest setpoint the HMI will let the user dial — *assumed, see below* |
| `0x0164FEB006` | M | 1 s | 12 | 6 × temp | water, compressor outlet, air inlet, evaporator 1, 2, 3 (**water is a rewrite target**) |
| `0x0164FEBA03` | M | 1 s | 5 | minmax | water temperature min / max |
| `0x0164FEBD03` | M | 1 s | 5 | minmax | compressor outlet temperature min / max |
| `0x0164FEC003` | M | 1 s | 5 | minmax | air inlet temperature min / max |
| `0x0164FEC303` | M | 1 s | 5 | minmax | evaporator 1 temperature min / max |
| `0x0164FEC603` | M | 1 s | 5 | minmax | evaporator 2 temperature min / max |
| `0x0164FEC903` | M | 1 s | 5 | minmax | evaporator 3 temperature min / max |
| `0x0164FEE203` | M | 1 s | 12 | cycle | cycle 1 active / count — possibly the electric element |
| `0x0164FEE503` | M | 1 s | 12 | cycle | cycle 2 active / count — possibly the compressor |
| `0x0164FEE803` | M | 1 s | 12 | cycle | cycle 3 active / count — possibly the demand period |
| `0x0164FEEB03` | M | 1 s | 12 | cycle | cycle 4 active / count — never observed running |
| `0x0164FEEE03` | M | 1 s | 12 | cycle | cycle 5 active / count — never observed running |
| `0x0164FEF103` | M | 1 s | 12 | cycle | cycle 6 active / count — possibly a start/stop transient |
| **`0x0164FF1403`** | M | 1 s | 3 | 3 × bool | input I2, input I1, heating active — **a rewrite target** |
| `0x0165000301` | H | init | 17 | text | HMI version |
| `0x0165000A01` | H | init | 13 | text | HMI model — *assumed, see below* |
| `0x0165FEF701` | H | 1 s | 1 | bool | heating element active — *assumed, see below* |

The firmware version and all three evaporator min/max pairs are decoded here but
not by the AquaMQTT fork, which documents them without implementing them.

### Assumed mappings

A subset of the table above whose meaning is the best available reading of the
evidence rather than an established fact. They are decoded and published exactly
like any other mapped header — `header::ASSUMED` in `catalog.h` lists them so
that "which meanings has this project actually established?" stays answerable
without reading prose. Treat a disagreement between one of these and the
appliance as evidence against the mapping, not as a fault.

| Header key | Entity | Evidence | What would settle it |
|---|---|---|---|
| `0x0164006E01` | `controller_model` | **none.** The name is inherited from earlier reverse engineering and has never been checked. The value is a `600U` + 8-digit string; whether that is a model or a serial, and which subassembly it belongs to, are both open — see *Identifiers* | a label on the MAIN board, or a second appliance: identical values ⇒ model, different ⇒ serial |
| `0x0165000A01` | `hmi_model` | **none**, exactly as above. Note the HMI puts this on the wire, but that does not make it the HMI's own attribute — the panel also transmits `0x0165152301`, an appliance property | a label on the HMI panel, or the same second-appliance test |
| `0x016414B701` | `setpoint_min` | see *Setpoint bounds* | the experiment described there |
| `0x0164158301` | `setpoint_max` | see *Setpoint bounds* | the experiment described there |
| `0x0165FEF701` | `heating_element_active` | three household-meter observations agree: `00` → `64` with +1200 W, `64` → `00` with the ~1700 W drop, and a 9-minute run that never left `00` and never passed ~500 W. Origin `H`, so a command rather than a report | a second appliance, or per-circuit metering. Also unresolved: the wire value is `00` or `64` (= 100) and has never been seen at another non-zero value, so a modulating element would show this should be a percentage, not a bool |

### Setpoint bounds

`0x016414B701` was catalogued as `setpoint` — the tank target temperature —
from the start, on nothing but the name inherited from earlier reverse
engineering. Two pieces of evidence now say it is the **low end of the range
the user may dial**, with `0x0164158301` as the high end, and that the user's
actual setpoint is not on the bus at all. Both are circumstantial; neither is
the direct test.

**The cloud API splits the same three numbers the same way.** A Cozytouch
capability dump for this exact appliance (`modelId` 1641, `longName`
`TD 200 VS ATE 1200M TYB V5S`) carries 50.0, 62.0 and 55.0 in separate slots.
The community `gduteil/cozytouch` integration wires the water-heater target
temperature to its bounds explicitly:

```python
_DHW_USER_TARGET_BOUNDS = {
    "lowestValueCapabilityId": 253,
    "highestValueCapabilityId": 252,
    "step": 1,
}
```

and in that dump capability 253 (`target_temperature_min`) is 50.0, capability
252 (`target_temperature_max`) is 62.0, and the target itself (22 / 231) is
55.0. The two bounds are stamped at pairing time and never move; the target
carries a recent timestamp. 50 and 62 each appear in two further slots
(`dhw_lowest_water_setpoint` / `water_temperature_limit`), 55 in none.

**The bus delivers the two as an adjacent pair, once, at init.**
`real_dual_bus_link_blackout.csv` has them 23 ms apart in the same round, both
MAIN-origin 2-byte `temp` answers, immediately before two more fixed nameplate
facts:

```
0164158301 -> 1838 = 62.00     highest
016414B701 -> 1388 = 50.00     lowest
0164FFDC01 -> 04B0 = 1200      element watts?
0165152301 -> 00C8 = 200       tank litres
```

That cadence and origin are wrong for a user setpoint and right for a bound:
the dial lives on the HMI panel, so a setpoint the user changed would travel
H→M as a `0x65` write, which nothing in any capture does. MAIN stating the
permitted range once per init, after which the panel constrains the dial
locally, explains every property of these two frames.

The parameter IDs are `0x14B7` (5303) and `0x1583` (5507), *not* adjacent in
register space — the pairing above is the HMI's polling order, not a
contiguous block. This also withdraws the earlier reading of `0x0164158301`
as the anti-legionella setpoint: 62 is the ceiling of the user range.

**What would settle it, and what it costs:** set the panel to a value that is
neither 50 nor 62, power-cycle the HMI to force the init burst, and read both
headers. Unchanged ⇒ bounds, and this section becomes fact. Moved ⇒
`0x016414B701` really is the setpoint and the catalogue reverts. One capture
answers both headers.

Confidence: moderate. One appliance, one capture, one cloud snapshot — and the
snapshot predates the capture by ten days, so the panel's setpoint at capture
time is not independently known. The cloud labels are `gduteil/cozytouch`'s own
reverse engineering, exactly the same status as this document's; only the
*values* in the dump are evidence.

### Unmapped messages

Headers that are known, expected, routine traffic, but whose meaning has not been
established. These must not be reported as anomalies. None of them may be
rewritten.

| Header key | Origin | Cadence | Len | Observed |
|---|---|---|---|---|
| `0x0164007001` | M | init | 2 | `083F` |
| `0x0164007101` | M | init | 2 | `0315` |
| `0x0164007501` | M | init | 1 | `02` |
| `0x0164152A01` | M | init | 2 | `0006` |
| `0x016421B601` | M | 1 s | 2 | `0000` |
| `0x0164FDED01` | M | 1 s | 1 | `00` |
| `0x0164FDEE01` | M | init | 1 | `00` — seen once, in the one captured initialisation burst |
| `0x0164FDFA01` | M | init | 1 | `05` |
| `0x0164FDFD01` | M | init | 1 | `00` |
| `0x0164FE0001` | M | init | 1 | `01` |
| `0x0164FED801` | M | 1 s | 1 | `00` |
| `0x0164FFDC01` | M | init | 2 | `04B0` (1200) |
| `0x0165152301` | H | init | 2 | `00C8` (200) — plausibly tank volume in litres |
| `0x016516B301` | H | 1 s | 1 | `00` or `01` |
| `0x0165FDF802` | H | init | 2 | `0007` |
| `0x0165FDFB02` | H | init | 2 | `0011` |
| `0x0165FDFE02` | H | init | 2 | `0001` |
| `0x0165FEF901` | H | 1 s | 1 | `00` or `64` — tracks the compressor's apparent run span |
| `0x0165FEFB01` | H | 1 s | 1 | `00` or `64` — spans the whole run, including the post-run |
| `0x0165FEFD01` | H | 1 s | 1 | `00` |
| `0x0165FEFF01` | H | 1 s | 1 | `00` |
| `0x0165FF0101` | H | 1 s | 5 | `0000000000` or `FFFFFFFF64` — held for ~8 s across each start and stop transient |
| `0x0165FF0301` | H | 1 s | 1 | `00` or `2D` — correlates with heat pump start/stop |

The four start/stop-correlated headers were previously listed with an `event`
cadence. `real_single_bus_idle_polling.csv` shows all four polled every round
alongside everything else, carrying their idle payload; it is the *value* that
is event-driven, not the frame. Every length and idle payload in this table that
appears in that capture matched it exactly.

Payload-less headers also observed during initialisation: `0x01640165FE`,
`0x016443130D`. Forward, count, ignore.

**Observed activation sequence** (water around 48 °C; the panel's setpoint at
the time was not recorded, and is not on the bus — see *Setpoint bounds*):

```
t+0.00  0165FEFB01  64
t+0.19  0165FF0301  2D
t+60.1  0165FF0101  FFFFFFFF64
t+67.8  0165FEF901  64
t+68.0  0165FF0101  0000000000
```

**Observed deactivation sequence**, 21 minutes later in the same session
(`real_dual_bus_deactivation.csv`), after the activation's minimum run time
expired. It is not a strict mirror: the element and compressor stop first, the
transient runs during the shutdown rather than before it, and a ~7 s post-run
follows.

```
t+0.00  0165FEF701  00      electric element off
t+0.03  0165FEF901  00      compressor off
t+1.06  0165FF0101  FFFFFFFF64
t+2.02  0164FF1403  heating active -> 0   (MAIN)
t+8.56  0165FEFB01  00
t+8.75  0165FF0101  0000000000
t+8.78  0165FF0301  00
```

### Identifiers

The initialisation burst carries five identity strings. Byte 1 says who *puts
the value on the wire*: `0x64` means MAIN supplies it, `0x65` means the HMI
supplies it. That is mechanical — it falls out of the framing rule — but it says
nothing about *whose attribute* the value is. The HMI also writes
`0x0165152301`, which looks like the tank volume: an appliance property,
transmitted by the panel. Transmitter and subject are not the same thing, so do
not use origin to argue that a field must belong to the side that sent it.

Values below are given as shapes, not as the reference unit's actual strings —
those are personal data and are not recorded in this repository. The committed
capture carries `ANON…` placeholders of identical length for the same reason;
see `real_dual_bus_link_blackout.csv`.

| Header key | Origin | Shape | What it is | Basis |
|---|---|---|---|---|
| `0x0164006601` | M | 15 digits | **appliance serial number** | the `N/S:` on the tank's rating plate, digit for digit |
| `0x0164006501` | M | 12 digits | **model / article code**, `1000` + the plate's six-digit `Code:` + `00` | the plate. The cloud dump carries the identical 12 digits too, but see below |
| `0x0164006E01` | M | 12 chars, `600U` + 8 digits | an identifier. Catalogued as `controller_model`; **whether it is a model or a serial, and which subassembly it belongs to, is undetermined** | nothing — the name is inherited, not established |
| `0x0165000A01` | H | 12 chars, `600U` + 8 digits | likewise, catalogued as `hmi_model`, same two open questions | nothing |
| `0x0164006701` | M | dotted version, e.g. `1.6.1` | power board version | inherited |

So the burst contains three distinct identifier namespaces — 15 digits, `1000…00`,
and `600U` + 8 digits — of which the first two are pinned to the rating plate and
the third is not pinned to anything.

What the two `600U…` strings are is genuinely open. Against them being models:
the product identity is already fully covered by `0x0164006501` and the plate,
which would make a model field redundant; the `600U` + running-number shape reads
like a counter; and the Cozytouch dump, which does carry model information
(`modelId`, `longName`, `modelFamily` are named by Atlantic's own API), contains
no `600U…` string anywhere. Against them being serials: nothing but the absence
of positive evidence. **This is format-and-absence reasoning, which is weak.** A
sticker on either board, or a second appliance (identical values ⇒ model,
different ⇒ serial), settles it in one observation; until then both names stay as
inherited guesses.

Two things *are* settled. `0x0164006501` is **not** a second serial number, which
is how an earlier version of this document described it. And the appliance serial
is `0x0164006601` — the only entry in this whole catalogue with corroboration
from outside the bus, since the rating plate is independent of both the protocol
and the cloud.

That independence matters, because the cloud muddies rather than confirms. The
Cozytouch capability dump for this same unit stores capabilities as bare numeric
IDs with no names: `capabilityId` 88 holds exactly the 12 digits of
`0x0164006501`, and `capabilityId` 98 holds a 15-digit number that is **not** the
one on the plate and on the bus. Both 15-digit numbers start `100`; they are
different numbers. What 98 identifies is unknown — not the gateway, whose
`serialNumber` in the same dump is a dashed `nnnn-nnnn-nnnn` form in an obviously
different namespace. Do not treat it as the appliance serial.

A caveat on anything sourced from that dump: the capability IDs are unnamed in
the API response. Names like "model name" or "product number" for them come from
the community `gduteil/cozytouch` integration's own mapping table, which is that
project's reverse engineering exactly as this document is ours. Only the *values*
are evidence; the labels are not.

## Control surface

Two MAIN → HMI frames may be rewritten, and at most one of them in any control mode: the input status frame, and the water temperature in the temperatures frame. Everything else is forwarded as received.

### Input status frame

The only control path observed to have an effect is the **input status frame
`0x0164FF1403`**, three bytes:

```
byte 0  external input I2   0 = inactive, 1 = active
byte 1  external input I1   0 = inactive, 1 = active
byte 2  heating active      0 = idle,     1 = heating   (status, read-only)
```

These inputs are the unit's photovoltaic / smart-grid contacts. The frame travels
MAIN → HMI. By rewriting bytes 0 and 1 on the way to the HMI, a man-in-the-middle
makes the HMI believe the physical contacts are in a given state, and the unit
behaves accordingly.

| Mode | I2 | I1 | Intended effect |
|---|---|---|---|
| `passthrough` | - | - | frame forwarded unmodified, real contacts apply |
| `normal` | 0 | 0 | normal scheduled operation |
| `eager` | 0 | 1 | heat now if possible (PV surplus semantics) |
| `off` | 1 | 0 | suppress heating |
| `boost` | 1 | 1 | maximum output |
| `force_temperature` | - | - | this frame forwarded unmodified; see *Temperatures frame* |

The `Intended effect` column is inherited from third-party documentation, not
measured here. On this project's hardware only `eager`, `boost` and
`passthrough` have ever been on the wire. **`off` and `normal` are untested**:
`off` has never been observed doing anything — the one attempt landed on an
appliance that had already shut down 12 s earlier — and `normal` is
indistinguishable from `passthrough` while the physical contacts are open.

**Deselecting appears not to stop a running unit.** Observed twice: a return to
`passthrough` 30 s into a run did not interrupt it, and a `boost` → `passthrough`
→ `eager` sequence mid-run produced no bus change at all. Two observations, both
of `passthrough`; whether `off` can abort a run is unknown.

**Run length is not fixed.** The appliance manual gives a 20–30 minute minimum
run time for an activation triggered through I1 or I2, but the two runs recorded
here lasted 20 m 42 s and 9 m 07 s, the second under a continuously asserted
`eager`. Both happened to end with compressor outlet at ~64–65 °C while tank
water was still rising or flat, which would be consistent with a discharge
temperature limit ending the run — but two runs on one appliance cannot
distinguish that from a setpoint, a timer, or something else entirely. Do not
rely on it.

**`boost` does not reliably start the electric element.** `0x0165FEF701` went to
`64` in one session (applied to an already-running compressor, water 5 K low) and
stayed `00` in another (applied from idle, water ~4 K higher, held 5 minutes,
metered power never above ~500 W). The meter agreed with `0x0165FEF701` both
times, so this is a statement about what `boost` does, not about what the frame
means. What gates the element is unknown.

### Temperatures frame

In the `force_temperature` mode the relay rewrites bytes 0 and 1 of the **temperatures frame `0x0164FEB006`**, the water temperature, on the way to the HMI:

```
reported = max(real, forced)      signed, 0.01 °C units
```

The Forced temperature is set with the `forced_temperature` number, defaults to 55.00 °C and is limited to 40.00 to 59.00 °C. When the real temperature is equal to or above it, the frame is forwarded unmodified. The intended effect is that the HMI sees a tank that is warm enough and does not start normal heating. [ADR 0004](adr/0004-hmi-never-told-water-is-colder.md) records why the HMI is never told the water is colder than it is.

**This mode is untested on hardware.** Set the Forced temperature at or above the panel setpoint: heating may still start if the setpoint is higher. Anti-legionella behaviour while forcing is unverified: the limit keeps the Forced temperature below the target of such a run (62 °C on this project's appliance, up to 70 °C reported), but how the HMI handles a run while it sees a constant temperature is unknown.

### Hard constraints

- Byte 2 of the input status frame must always be copied through from the
  original frame. It is a status report, not a command.
- Bytes 2 to 11 of the temperatures frame, the other five temperatures, must always be copied through from the original frame.
- The water temperature sent to the HMI must never be lower than the one MAIN reported.
- The water temperature min/max frame `0x0164FEBA03` is never rewritten.
- The rewrite applies only when the header matches exactly **and** the payload
  length is exactly 3 (input status) or 12 (temperatures), fully received,
  **and** the CRC of the received frame was valid. Otherwise pass through
  untouched.
- After rewriting, recompute the CRC over the whole frame and rewrite the two
  trailing bytes.
- This only works in MITM mode.
- The effect of the input status rewrite depends on the unit being configured, via its own HMI menu, to use
  PV or smart-grid inputs. If it is not, the rewrite is accepted on the bus but
  does nothing.

**No other writable parameter is known.** Do not attempt to synthesise `0x65`
write frames for setpoint or mode; the unit's acceptance criteria are unknown and
a malformed write is a real risk to the appliance.

## Open questions

A user with hardware can close these:

1. What is MAIN's actual response deadline after an HMI request? **Settled from
   both ends, on one appliance.** The *floor*: across all five committed idle /
   activation `real_dual_bus_*.csv` captures (1499 request/answer pairs), the
   gap between the HMI request's last byte and the start of MAIN's answer — the
   answer's own transmit time at 38400 8N1 subtracted off — is never below
   3.75 ms, with a median of 4.56 ms and a maximum of 6.4 ms, all recorded with
   the MITM relay already in circuit. The *ceiling*:
   `real_dual_bus_link_blackout.csv` measures the first-miss timeout directly at
   **~470 ms** (see *Losing and regaining MAIN*), and the penalty for exceeding
   it is mild — the HMI retries the same request twice more before skipping it,
   and only re-initialises after a whole round of failures. So the budget a
   relay has to stay inside is roughly two orders of magnitude above
   `relay_latency_max_us`, which has been observed at 5.8 ms. Caveats: these are
   capture-flush timestamps, not wire timestamps, so they carry FIFO and
   poll-loop jitter; and one appliance recorded all of it.
2. Which of `0x0164152A01`, `0x0164FDFA01` or another init-only field carries
   the anti-legionella setpoint, if any does? `0x0164158301` was the candidate
   and is no longer — see *Setpoint bounds*.
3. Do the six cycle counters map to compressor, fan, defrost, electric element…?
   Candidate labels for cycles 1, 2, 3 and 6 are proposed in *Cycle triplet
   semantics* on the strength of one activation; only cycles 1 and 2 have
   corroboration outside the bus, both from the same household meter. Cycles 3
   and 6 have none. Cycles 4 and 5 did not run once across two sessions spanning
   full heating cycles, so there is no hypothesis for them at all. Confirming
   any of these needs a second appliance, firmware documentation, or per-circuit
   power measurement.
4. Is `0x0165152301` the tank volume?
5. What does the HMI do if a frame arrives with a valid CRC but altered content it
   did not expect? This establishes how much rewrite freedom exists.
6. What do the four activation-correlated unmapped headers (`0x0165FEF901`,
   `0x0165FEFB01`, `0x0165FF0101`, `0x0165FF0301`) actually encode? Narrowed:
   `0x0165FEF901` tracks the compressor's apparent run span and `0x0165FF0101`
   brackets both transients. What `0x0165FEFB01` and `0x0165FF0301` add over
   those two, and why `0x0165FEFB01` alone spans the post-run, is still open.
7. Is state 0 really the running state of every cycle? Two sessions say yes —
   see *Cycle triplet semantics* — but the reading has only ever been checked
   against this one appliance.
8. Is the element's power level fixed? `0x0165FEF701` and `0x0165FEF901` both
   carry `64` = 100, which reads like a percentage, but no capture has shown
   either at any other non-zero value. A unit with a modulating element or
   compressor would settle it.
9. What ends a run? Observed lengths of 20 m 42 s and 9 m 07 s, both finishing
   with compressor outlet at ~64–65 °C. Candidates: a discharge temperature
   limit, a water setpoint, a timer, or the manual's minimum run time elapsing.
   Two runs cannot separate them; a run started from a cold compressor outlet
   would be the cheapest discriminator.
10. Does `off` (I2=1, I1=0) do anything at all? It has never been asserted
    against a running unit, nor against an idle unit that wanted to heat.
