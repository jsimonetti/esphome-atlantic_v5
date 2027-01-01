#include "relay_policy.h"

#include <cstring>

namespace atlantic_v5 {

void RelayPolicy::set_forced_temperature(int16_t centi_c) {
  if (centi_c < FORCED_TEMPERATURE_MIN)
    centi_c = FORCED_TEMPERATURE_MIN;
  else if (centi_c > FORCED_TEMPERATURE_MAX)
    centi_c = FORCED_TEMPERATURE_MAX;
  forced_temperature_.store(centi_c, std::memory_order_relaxed);
}

bool RelayPolicy::apply(Frame &f) const {
  switch (f.header_key()) {
    case INPUT_STATUS_HEADER_KEY:
      return apply_input_status(f);
    case TEMPERATURES_HEADER_KEY:
      return apply_temperatures(f);
    default:
      return false;
  }
}

bool RelayPolicy::apply_temperatures(Frame &f) const {
  if (control_mode() != ControlMode::FORCE_TEMPERATURE)
    return false;
  // Declared *and* present, as for the input-status frame below.
  if (f.payload_len() != TEMPERATURES_PAYLOAD_LEN || f.buffered_payload_len() < TEMPERATURES_PAYLOAD_LEN)
    return false;
  if (!f.crc_valid())
    return false;

  // The HMI is never told the water is colder than it is (ADR 0004). Signed: the
  // wire value is two's complement.
  const int16_t real = static_cast<int16_t>((static_cast<uint16_t>(f.payload()[0]) << 8) | f.payload()[1]);
  const int16_t forced = forced_temperature_.load(std::memory_order_relaxed);
  if (real >= forced)
    return false;

  uint8_t new_payload[TEMPERATURES_PAYLOAD_LEN];
  std::memcpy(new_payload, f.payload(), sizeof(new_payload));
  new_payload[0] = static_cast<uint8_t>(static_cast<uint16_t>(forced) >> 8);
  new_payload[1] = static_cast<uint8_t>(static_cast<uint16_t>(forced) & 0xFF);
  f.replace_payload(new_payload);
  return true;
}

bool RelayPolicy::apply_input_status(Frame &f) const {
  // Declared *and* present: payload()[2] is read below, and a frame closed
  // early by the silence backstop can claim bytes it never carried.
  if (f.payload_len() != INPUT_STATUS_PAYLOAD_LEN || f.buffered_payload_len() < INPUT_STATUS_PAYLOAD_LEN)
    return false;
  if (!f.crc_valid())
    return false;

  uint8_t i2, i1;
  switch (control_mode()) {
    case ControlMode::NORMAL:
      i2 = 0;
      i1 = 0;
      break;
    case ControlMode::EAGER:
      i2 = 0;
      i1 = 1;
      break;
    case ControlMode::OFF:
      i2 = 1;
      i1 = 0;
      break;
    case ControlMode::BOOST:
      i2 = 1;
      i1 = 1;
      break;
    case ControlMode::PASSTHROUGH:
    case ControlMode::FORCE_TEMPERATURE:
    default:
      return false;
  }

  const uint8_t new_payload[INPUT_STATUS_PAYLOAD_LEN] = {i2, i1, f.payload()[2]};
  f.replace_payload(new_payload);
  return true;
}

}  // namespace atlantic_v5
