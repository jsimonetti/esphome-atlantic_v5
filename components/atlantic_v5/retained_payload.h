// L1 core. Host-compilable: no esp-idf, no ESPHome, no Arduino, no exceptions, no heap.
#pragma once

#include <cstdint>

#include "init_values.h"
#include "retention.h"

namespace atlantic_v5 {

// What a RetentionBlock carries across a software restart: three independent
// sections, the init-cadence values (init_values.h), the cold water temperature
// and the Forced temperature. The last two are set by the user and are not
// observations (ADR 0003).
//
// Layout: flags(1), then if bit 0 an init section u16 length + InitValueStore
// encoding, then if bit 1 the cold water temperature as a native-endian float
// (the block never leaves the device), then if bit 2 the Forced temperature as
// an i16 in 0.01 degC, RelayPolicy's own unit. Integers are little-endian. Any
// other bit, a short or long input, or a temperature outside its number's range
// rejects the whole payload.
//
// A new section takes the next bit and goes last, so that a payload written by
// an earlier firmware keeps its meaning and LAYOUT_VERSION can stay as it is.
class RetainedPayload {
 public:
  static constexpr uint16_t MAX_ENCODED = 1 + 2 + InitValueStore::MAX_ENCODED + 4 + 2;

  // Returns the bytes written, or 0 when there is nothing to retain or it does
  // not fit. cold and forced may be null.
  static uint16_t encode(const InitValueStore &init, const float *cold, const int16_t *forced, uint8_t *out,
                         uint16_t cap);

  // All-or-nothing: on false, every output is left unchanged.
  static bool decode(const uint8_t *data, uint16_t len, InitValueStore &init, bool &has_cold, float &cold,
                     bool &has_forced, int16_t &forced);
};

static_assert(RetainedPayload::MAX_ENCODED <= RetentionBlock::CAPACITY,
              "the retention block must hold every init-cadence value and both user-set temperatures");

}  // namespace atlantic_v5
