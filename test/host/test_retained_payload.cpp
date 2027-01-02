// Core test: the retained payload's three sections (init-cadence values, the cold
// water temperature and the Forced temperature) and what it refuses to decode.
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "catalog.h"
#include "crc16.h"
#include "init_values.h"
#include "retained_payload.h"
#include "retention.h"
#include "test_harness.h"

using atlantic_v5::DecodedValue;
using atlantic_v5::InitValueStore;
using atlantic_v5::RetainedPayload;
using atlantic_v5::RetentionBlock;

namespace {

DecodedValue float_value(uint16_t id, float f) {
  DecodedValue v{};
  v.kind = DecodedValue::Kind::FLOAT;
  v.id = id;
  v.f = f;
  return v;
}

DecodedValue text_value(uint16_t id, const char *s) {
  DecodedValue v{};
  v.kind = DecodedValue::Kind::TEXT;
  v.id = id;
  std::strncpy(v.text, s, sizeof(v.text) - 1);
  return v;
}

size_t held(const InitValueStore &s) {
  size_t n = 0;
  s.each([](void *ctx, const DecodedValue &) { ++*static_cast<size_t *>(ctx); }, &n);
  return n;
}

void fill(InitValueStore &s) {
  s.observe(text_value(atlantic_v5::ENT_APPLIANCE_SERIAL, "100626280202173"));
  s.observe(float_value(atlantic_v5::ENT_SETPOINT_MAX, 62.0f));
}

std::vector<uint8_t> encode(const InitValueStore &s, const float *cold, const int16_t *forced = nullptr) {
  uint8_t buf[RetainedPayload::MAX_ENCODED];
  const uint16_t len = RetainedPayload::encode(s, cold, forced, buf, sizeof(buf));
  return std::vector<uint8_t>(buf, buf + len);
}

struct Decoded {
  InitValueStore init;
  bool has_cold = false;
  float cold = -1.0f;
  bool has_forced = false;
  int16_t forced = -1;
};

bool decode(const std::vector<uint8_t> &b, Decoded &d) {
  return RetainedPayload::decode(b.data(), static_cast<uint16_t>(b.size()), d.init, d.has_cold, d.cold, d.has_forced,
                                 d.forced);
}

bool decode(const std::vector<uint8_t> &b, InitValueStore &s, bool &has_cold, float &cold) {
  bool has_forced = false;
  int16_t forced = 0;
  return RetainedPayload::decode(b.data(), static_cast<uint16_t>(b.size()), s, has_cold, cold, has_forced, forced);
}

void test_cold_only_round_trips() {
  InitValueStore src;
  const float cold = 12.5f;
  const auto bytes = encode(src, &cold);
  CHECK(!bytes.empty());

  InitValueStore dst;
  bool has_cold = false;
  float got = 0;
  CHECK(decode(bytes, dst, has_cold, got));
  CHECK(has_cold);
  CHECK(got == 12.5f);
  CHECK(held(dst) == 0);
}

void test_init_only_round_trips_without_cold() {
  InitValueStore src;
  fill(src);
  const auto bytes = encode(src, nullptr);
  CHECK(!bytes.empty());

  InitValueStore dst;
  bool has_cold = true;
  float got = 0;
  CHECK(decode(bytes, dst, has_cold, got));
  CHECK(!has_cold);
  CHECK(held(dst) == 2);
}

void test_both_sections_round_trip() {
  InitValueStore src;
  fill(src);
  const float cold = 8.0f;
  const auto bytes = encode(src, &cold);

  InitValueStore dst;
  bool has_cold = false;
  float got = 0;
  CHECK(decode(bytes, dst, has_cold, got));
  CHECK(has_cold && got == 8.0f);
  CHECK(held(dst) == 2);
}

void test_forced_only_round_trips() {
  const int16_t forced = 5230;
  const auto bytes = encode(InitValueStore{}, nullptr, &forced);
  CHECK(!bytes.empty());

  Decoded d;
  CHECK(decode(bytes, d));
  CHECK(d.has_forced && d.forced == 5230);
  CHECK(!d.has_cold);
  CHECK(held(d.init) == 0);
}

void test_forced_round_trips_with_each_other_section() {
  const float cold = 8.0f;
  const int16_t forced = 4150;
  for (bool with_init : {false, true}) {
    for (bool with_cold : {false, true}) {
      InitValueStore src;
      if (with_init)
        fill(src);
      Decoded d;
      CHECK(decode(encode(src, with_cold ? &cold : nullptr, &forced), d));
      CHECK(d.has_forced && d.forced == 4150);
      CHECK(d.has_cold == with_cold);
      CHECK(d.cold == (with_cold ? 8.0f : -1.0f));
      CHECK(held(d.init) == (with_init ? 2u : 0u));
    }
  }
}

// Bytes printed by the encoder before the Forced temperature section existed.
// Refusing them would blank the init-cadence values on a firmware upgrade.
void test_previous_firmware_payload_still_decodes() {
  CHECK(RetentionBlock::LAYOUT_VERSION == 3);

  const std::vector<uint8_t> bytes = {
      0x03,                                            // init and cold sections
      0x11, 0x00,                                      // init section: 17 bytes
      0x02,                                            // two records
      0x01, 0x00, 0x02, 0x04, 0x31, 0x30, 0x30, 0x36,  // appliance_serial, text, "1006"
      0x06, 0x00, 0x00, 0x04, 0x00, 0x00, 0x78, 0x42,  // setpoint_max, float, 62.0
      0x00, 0x00, 0x48, 0x41,                          // cold water temperature, 12.5
  };
  Decoded d;
  CHECK(decode(bytes, d));
  CHECK(d.has_cold && d.cold == 12.5f);
  CHECK(!d.has_forced);
  CHECK(held(d.init) == 2);
  CHECK(d.init.observe(text_value(atlantic_v5::ENT_APPLIANCE_SERIAL, "1006")) ==
        InitValueStore::Observation::UNCHANGED);
  CHECK(d.init.observe(float_value(atlantic_v5::ENT_SETPOINT_MAX, 62.0f)) ==
        InitValueStore::Observation::UNCHANGED);
}

void test_nothing_to_retain_encodes_nothing() {
  InitValueStore src;
  uint8_t buf[RetainedPayload::MAX_ENCODED];
  CHECK(RetainedPayload::encode(src, nullptr, nullptr, buf, sizeof(buf)) == 0);
}

void test_largest_payload_fits_the_block() {
  InitValueStore src;
  for (uint16_t id : atlantic_v5::INIT_CADENCE)
    src.observe(text_value(id, "01234567890123456789012"));  // 23 characters, the widest value
  const float cold = 30.0f;
  const int16_t forced = 5900;
  const auto bytes = encode(src, &cold, &forced);
  CHECK(bytes.size() == RetainedPayload::MAX_ENCODED);

  RetentionBlock block;
  CHECK(block.store(bytes.data(), static_cast<uint16_t>(bytes.size())));
  uint8_t out[RetentionBlock::CAPACITY];
  uint16_t out_len = 0;
  CHECK(block.load(out, sizeof(out), out_len));
  Decoded d;
  CHECK(decode({out, out + out_len}, d));
  CHECK(held(d.init) == 9);
  CHECK(d.has_cold && d.cold == 30.0f);
  CHECK(d.has_forced && d.forced == 5900);
}

void test_malformed_payloads_are_rejected() {
  InitValueStore src;
  fill(src);
  const float cold = 8.0f;
  const int16_t forced = 5230;
  const auto good = encode(src, &cold, &forced);

  InitValueStore dst;
  bool has_cold = false;
  float got = 0;

  CHECK(!decode({}, dst, has_cold, got));

  // Every strict prefix is rejected.
  for (size_t len = 1; len < good.size(); len++) {
    CHECK(!decode({good.begin(), good.begin() + static_cast<long>(len)}, dst, has_cold, got));
    CHECK(held(dst) == 0);
  }

  auto trailing = good;
  trailing.push_back(0);
  CHECK(!decode(trailing, dst, has_cold, got));

  // Unknown section flag.
  auto flags = good;
  flags[0] |= 0x80;
  CHECK(!decode(flags, dst, has_cold, got));

  // No sections at all is not a payload.
  CHECK(!decode({0x00}, dst, has_cold, got));
}

void test_out_of_range_or_non_finite_cold_is_rejected() {
  InitValueStore src;
  InitValueStore dst;
  bool has_cold = false;
  float got = 0;
  for (float bad : {-0.5f, 30.5f, std::nanf(""), INFINITY}) {
    const auto bytes = encode(src, &bad);
    CHECK(!decode(bytes, dst, has_cold, got));
  }
  for (float edge : {0.0f, 30.0f}) {
    const auto bytes = encode(src, &edge);
    CHECK(decode(bytes, dst, has_cold, got));
  }
}

// A bad cold section must not leave the init values half-restored.
void test_bad_cold_section_leaves_init_store_empty() {
  InitValueStore src;
  fill(src);
  const float cold = 8.0f;
  auto bytes = encode(src, &cold);
  // The cold float is the last four bytes: make it NaN.
  const float nan = std::nanf("");
  std::memcpy(bytes.data() + bytes.size() - 4, &nan, 4);

  InitValueStore dst;
  bool has_cold = false;
  float got = 0;
  CHECK(!decode(bytes, dst, has_cold, got));
  CHECK(held(dst) == 0);
}

// The unit is 0.01 degC, so every bit pattern is a finite number and the range
// is the whole check. Decoding into set outputs shows that they are left alone.
void test_out_of_range_forced_is_rejected_and_changes_nothing() {
  InitValueStore src;
  fill(src);
  const float cold = 8.0f;
  for (int16_t bad : {INT16_MIN, -1, 0, 3999, 5901, INT16_MAX}) {
    const auto bytes = encode(src, &cold, &bad);
    Decoded d;
    d.has_cold = true;
    d.cold = 20.0f;
    d.has_forced = true;
    d.forced = 4500;
    CHECK(!decode(bytes, d));
    CHECK(held(d.init) == 0);
    CHECK(d.has_cold && d.cold == 20.0f);
    CHECK(d.has_forced && d.forced == 4500);
  }
  for (int16_t edge : {4000, 5900}) {
    Decoded d;
    CHECK(decode(encode(src, &cold, &edge), d));
    CHECK(d.has_forced && d.forced == edge);
  }
}

// A block written by the previous layout (init-cadence encoding as the whole
// payload) is refused by the guard before any decoder sees it.
void test_previous_layout_block_is_rejected() {
  CHECK(RetentionBlock::LAYOUT_VERSION >= 3);

  RetentionBlock block;
  std::memset(&block, 0xA5, sizeof(block));
  InitValueStore src;
  fill(src);
  const auto bytes = encode(src, nullptr);
  CHECK(block.store(bytes.data(), static_cast<uint16_t>(bytes.size())));

  uint8_t out[RetentionBlock::CAPACITY];
  uint16_t out_len = 0;
  CHECK(block.load(out, sizeof(out), out_len));

  // Offsets: magic 0-3, crc 4-5, layout version 6-7, payload length 8-9. Patch
  // the version and re-seal the CRC, so only the version check can refuse it.
  auto *raw = reinterpret_cast<uint8_t *>(&block);
  auto reseal = [&] {
    const uint16_t crc = atlantic_v5::crc16_modbus(raw + 6, 4 + out_len);
    raw[4] = static_cast<uint8_t>(crc);
    raw[5] = static_cast<uint8_t>(crc >> 8);
  };
  reseal();
  CHECK(block.load(out, sizeof(out), out_len));  // control: resealing alone is accepted
  raw[6] = 2;
  raw[7] = 0;
  reseal();
  CHECK(!block.load(out, sizeof(out), out_len));
}

}  // namespace

int main() {
  test_cold_only_round_trips();
  test_init_only_round_trips_without_cold();
  test_both_sections_round_trip();
  test_forced_only_round_trips();
  test_forced_round_trips_with_each_other_section();
  test_previous_firmware_payload_still_decodes();
  test_nothing_to_retain_encodes_nothing();
  test_largest_payload_fits_the_block();
  test_malformed_payloads_are_rejected();
  test_out_of_range_or_non_finite_cold_is_rejected();
  test_bad_cold_section_leaves_init_store_empty();
  test_out_of_range_forced_is_rejected_and_changes_nothing();
  test_previous_layout_block_is_rejected();
  TEST_MAIN_RETURN();
}
