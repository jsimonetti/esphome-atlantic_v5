// L1 core. Host-compilable: no esp-idf, no ESPHome, no Arduino, no exceptions, no heap.
#pragma once

#include <atomic>

#include "frame.h"
#include "types.h"

namespace atlantic_v5 {

// The only rewrites the codebase is allowed to perform: the input-status frame and
// the water temperature in the temperatures frame (docs/protocol.md "Control
// surface"). The control mode and the Forced temperature are written from the main
// loop and read from the relay task/thread, hence atomics rather than a lock.
class RelayPolicy {
 public:
  static constexpr uint64_t INPUT_STATUS_HEADER_KEY = 0x0164FF1403ULL;
  static constexpr uint8_t INPUT_STATUS_PAYLOAD_LEN = 3;
  static constexpr uint64_t TEMPERATURES_HEADER_KEY = 0x0164FEB006ULL;
  static constexpr uint8_t TEMPERATURES_PAYLOAD_LEN = 12;
  static_assert(TEMPERATURES_PAYLOAD_LEN <= OBSERVED_PAYLOAD_MAX, "the observed payload must fit the snapshot");

  void set_control_mode(ControlMode m) { mode_.store(static_cast<uint8_t>(m), std::memory_order_relaxed); }
  ControlMode control_mode() const {
    return static_cast<ControlMode>(mode_.load(std::memory_order_relaxed));
  }

  // In 0.01 degC, clamped to FORCED_TEMPERATURE_MIN .. FORCED_TEMPERATURE_MAX here
  // so that no write path can exceed the limits. Only used in FORCE_TEMPERATURE.
  void set_forced_temperature(int16_t centi_c);
  int16_t forced_temperature() const { return forced_temperature_.load(std::memory_order_relaxed); }

  // Rewrites f's payload in place and returns true if it did so. A no-op (returns
  // false, f untouched) unless the header, payload length and CRC all match exactly
  // and the mode applies to that frame: NORMAL, EAGER, OFF and BOOST to the
  // input-status frame, FORCE_TEMPERATURE to the temperatures frame, and there only
  // while the real water temperature is below the Forced temperature. Everything but
  // I2/I1 or the water temperature is always copied through unchanged.
  bool apply(Frame &f) const;

 private:
  bool apply_input_status(Frame &f) const;
  bool apply_temperatures(Frame &f) const;

  std::atomic<uint8_t> mode_{static_cast<uint8_t>(ControlMode::PASSTHROUGH)};
  std::atomic<int16_t> forced_temperature_{FORCED_TEMPERATURE_DEFAULT};
};

}  // namespace atlantic_v5
