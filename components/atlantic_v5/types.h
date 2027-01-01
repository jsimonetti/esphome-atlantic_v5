// L1 core type. Host-compilable: no esp-idf, no ESPHome, no Arduino, no exceptions, no heap.
#pragma once

#include <cstddef>
#include <cstdint>

namespace atlantic_v5 {

static constexpr size_t MAX_FRAME = 32;  // 29 bytes observed on the wire, rounded up
static constexpr size_t HEADER_LEN = 5;
// What's left of MAX_FRAME after the header, the length byte and the CRC.
static constexpr size_t MAX_PAYLOAD = MAX_FRAME - HEADER_LEN - 3;
static constexpr uint32_t BAUD = 38400;

// Largest payload the relay snapshots before a rewrite: the 12-byte temperatures
// payload, the longer of the two rewritable frames (docs/protocol.md, control surface).
// Lives here rather than on RelayPolicy because FrameEvent carries a copy of that
// payload and must not depend on the policy layer.
static constexpr size_t OBSERVED_PAYLOAD_MAX = 12;

// Forced temperature limits and default, in the wire unit (0.01 degC). The maximum
// stays below the anti-legionella target (ADR 0004). number.py states the same limits.
static constexpr int16_t FORCED_TEMPERATURE_MIN = 4000;
static constexpr int16_t FORCED_TEMPERATURE_MAX = 5900;
static constexpr int16_t FORCED_TEMPERATURE_DEFAULT = 5500;

// Which party a byte stream or Frame came from. BUS is only meaningful for a
// single-wire listener capture, where direction isn't separable at the wire.
enum class Channel : uint8_t { HMI = 0, MAIN = 1, BUS = 2 };

// Channel narrowed to {HMI, MAIN}: the two physical BusIo sides in MITM mode.
using Side = Channel;

// A transport-layer Side's current pin-drive state. Not to be confused with
// the message catalogue's Origin (M/H), which is a property of frame data.
enum class LineMode : uint8_t { RX = 0, TX = 1 };

// What crosses the relay-task -> main-loop thread boundary.
struct FrameEvent {
  uint8_t data[MAX_FRAME];
  uint8_t len;
  Channel channel;
  bool modified;
  bool crc_ok;
  uint32_t t_us;  // arrival of the last byte
  // Payload as received, before the rewrite. Meaningful only when modified and
  // observed_len > 0; decoding this rather than data is what makes entities
  // report what MAIN said (ADR 0002).
  uint8_t observed_payload[OBSERVED_PAYLOAD_MAX];
  uint8_t observed_len;
};

enum class ControlMode : uint8_t {
  PASSTHROUGH = 0,
  NORMAL = 1,
  EAGER = 2,
  OFF = 3,
  BOOST = 4,
  FORCE_TEMPERATURE = 5,
};

}  // namespace atlantic_v5
