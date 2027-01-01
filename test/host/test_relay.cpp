// Host test: Relay driven purely by BusIo + a mock clock — forwarding
// decisions, the rewrite hook, echo accounting, and the silence backstop.
// No hardware, no Decoder dependency.

// This file is the control case for the link blackout's compile-time gate
// (test_link_blackout.cpp is the other half): everything asserted below is
// asserted about a Relay that has no drop path compiled into it at all.
#ifdef ATLANTIC_V5_LINK_BLACKOUT
#error "test_relay must be built without ATLANTIC_V5_LINK_BLACKOUT"
#endif

#include <cstdint>
#include <cstring>
#include <deque>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "bus_io.h"
#include "catalog.h"
#include "crc16.h"
#include "decoder.h"
#include "frame.h"
#include "relay.h"
#include "relay_policy.h"
#include "test_harness.h"
#include "types.h"

#ifndef CAPTURES_DIR
#define CAPTURES_DIR "test/captures"
#endif

namespace {

using atlantic_v5::BusIo;
using atlantic_v5::Channel;
using atlantic_v5::Frame;
using atlantic_v5::Relay;
using atlantic_v5::RelayPolicy;

// Host-only BusIo double: reads are chunks queued with an arrival timestamp, only
// handed back once the mock clock (set_now) reaches that timestamp. Writes and
// flush_input() calls are recorded for assertions.
class MockBusIo : public BusIo {
 public:
  void queue(uint32_t t_us, std::vector<uint8_t> bytes) { pending_.push_back({t_us, std::move(bytes)}); }

  int read(uint8_t *dst, size_t max, uint32_t /*timeout_us*/) override {
    if (pending_.empty() || pending_.front().t_us > now_)
      return 0;
    auto &front = pending_.front();
    size_t n = std::min(max, front.bytes.size());
    std::memcpy(dst, front.bytes.data(), n);
    pending_.pop_front();
    return static_cast<int>(n);
  }

  void write(const uint8_t *src, size_t len) override {
    std::vector<uint8_t> bytes(src, src + len);
    writes_.push_back(bytes);
    if (order_log_)
      order_log_->push_back(bytes);
  }

  void flush_input() override { flush_count_++; }
  uint32_t now_us() override { return now_; }
  void set_now(uint32_t t) { now_ = t; }

  std::vector<std::vector<uint8_t>> writes_;
  uint32_t flush_count_ = 0;
  std::vector<std::vector<uint8_t>> *order_log_ = nullptr;

 private:
  struct Chunk {
    uint32_t t_us;
    std::vector<uint8_t> bytes;
  };
  std::deque<Chunk> pending_;
  uint32_t now_ = 0;
};

std::vector<uint8_t> parse_hex(const std::string &hex) {
  std::vector<uint8_t> out;
  out.reserve(hex.size() / 2);
  for (size_t i = 0; i + 1 < hex.size(); i += 2)
    out.push_back(static_cast<uint8_t>(std::stoul(hex.substr(i, 2), nullptr, 16)));
  return out;
}

Channel parse_channel(const std::string &s) {
  if (s == "hmi")
    return Channel::HMI;
  if (s == "main")
    return Channel::MAIN;
  return Channel::BUS;
}

struct Row {
  uint32_t t_us;
  Channel channel;
  std::vector<uint8_t> bytes;
};

std::vector<Row> load_capture(const std::string &path) {
  std::vector<Row> rows;
  std::ifstream in(path);
  CHECK(in.is_open());
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#')
      continue;
    std::stringstream ss(line);
    std::string ts, channel, hex;
    std::getline(ss, ts, ',');
    std::getline(ss, channel, ',');
    std::getline(ss, hex, ',');
    rows.push_back({static_cast<uint32_t>(std::stoul(ts)), parse_channel(channel), parse_hex(hex)});
  }
  return rows;
}

// Recomputes a trailing little-endian CRC-16/MODBUS over frame[0..len-2), matching
// Frame::replace_payload, so expectations don't rely on a hand-computed magic number.
void append_crc(std::vector<uint8_t> &frame) {
  uint16_t crc = atlantic_v5::crc16_modbus(frame.data(), frame.size() - 2);
  frame[frame.size() - 2] = static_cast<uint8_t>(crc & 0xFF);
  frame[frame.size() - 1] = static_cast<uint8_t>((crc >> 8) & 0xFF);
}

using atlantic_v5::ControlMode;

// A temperatures frame: the given water temperature (0.01 degC), then compressor
// outlet 60.00, air inlet -2.50 and evaporators 5.00/6.00/7.00.
std::vector<uint8_t> temperatures_frame(int16_t water) {
  const uint16_t w = static_cast<uint16_t>(water);
  std::vector<uint8_t> frame{0x01, 0x64, 0xFE, 0xB0, 0x06, 0x0C, static_cast<uint8_t>(w >> 8),
                             static_cast<uint8_t>(w & 0xFF), 0x17, 0x70, 0xFF, 0x06, 0x01, 0xF4,
                             0x02, 0x58, 0x02, 0xBC, 0x00, 0x00};
  append_crc(frame);
  return frame;
}

// One relay that frames are sent through from the MAIN side, one at a time.
struct MainToHmi {
  MockBusIo hmi_io, main_io;
  RelayPolicy policy;
  Relay relay{hmi_io, main_io, policy};
  uint32_t t_us = 1000;
  // Water temperature the decoder yields, following loop_mitm()'s sequence.
  float decoded_water = -1000.0f;
  uint8_t observed_len = 0;

  MainToHmi() {
    relay.set_frame_sink(
        [](void *ctx, Channel, const Frame &sent, const uint8_t *observed, uint8_t len, uint32_t) {
          auto *self = static_cast<MainToHmi *>(ctx);
          self->observed_len = len;
          Frame f = sent;
          if (observed != nullptr)
            f.replace_payload(observed);
          atlantic_v5::Decoder decoder;
          decoder.decode(
              f,
              [](void *out, const atlantic_v5::DecodedValue &v) {
                if (v.id == atlantic_v5::ENT_WATER_TEMPERATURE)
                  *static_cast<float *>(out) = v.f;
              },
              &self->decoded_water);
        },
        this);
  }

  // Returns the bytes the HMI receives for frame.
  std::vector<uint8_t> send(const std::vector<uint8_t> &frame) {
    hmi_io.writes_.clear();
    main_io.queue(t_us, frame);
    hmi_io.set_now(t_us);
    main_io.set_now(t_us);
    relay.poll(t_us);
    t_us += 100'000;
    CHECK(hmi_io.writes_.size() == 1);
    return hmi_io.writes_.empty() ? std::vector<uint8_t>{} : hmi_io.writes_.front();
  }
};

}  // namespace

int main() {
  // --- Clean replay, PASSTHROUGH: every input frame forwarded exactly once, in
  // order, byte-identical on the opposite side. ---
  {
    auto rows = load_capture(std::string(CAPTURES_DIR) + "/synthetic_dual_bus_basic.csv");
    CHECK(rows.size() >= 14);

    MockBusIo hmi_io, main_io;
    std::vector<std::vector<uint8_t>> forwarded_in_order;
    hmi_io.order_log_ = &forwarded_in_order;
    main_io.order_log_ = &forwarded_in_order;

    RelayPolicy policy;  // defaults to PASSTHROUGH
    Relay relay(hmi_io, main_io, policy);

    for (const auto &row : rows) {
      CHECK(row.channel == Channel::HMI || row.channel == Channel::MAIN);
      (row.channel == Channel::HMI ? hmi_io : main_io).queue(row.t_us, row.bytes);
      hmi_io.set_now(row.t_us);
      main_io.set_now(row.t_us);
      relay.poll(row.t_us);
    }

    CHECK(relay.stats().frames_relayed == rows.size());
    CHECK(relay.stats().rewrites_applied == 0);
    CHECK(forwarded_in_order.size() == rows.size());
    for (size_t i = 0; i < rows.size(); i++)
      CHECK(forwarded_in_order[i] == rows[i].bytes);

    // No CRC errors or dropped bytes on a clean capture, on either side's assembler,
    // and every closed frame counts as valid.
    CHECK(relay.hmi_stats().crc_errors == 0 && relay.main_stats().crc_errors == 0);
    CHECK(relay.hmi_stats().dropped_bytes == 0 && relay.main_stats().dropped_bytes == 0);
    CHECK(relay.hmi_stats().valid_frames == relay.hmi_stats().frames);
    CHECK(relay.main_stats().valid_frames == relay.main_stats().frames);

    // Forwarding latency budget: <= 1ms excluding fixed transmit time.
    CHECK(relay.stats().latency_samples == rows.size());
    CHECK(relay.stats().latency_max_us <= 1000);
  }

  // --- Rewrite hook: the input-status frame's I2/I1 bytes are replaced
  // per the active control mode, byte 2 (heating status) is always copied through,
  // and the CRC is recomputed. Everything else about the frame is untouched. ---
  {
    auto rows = load_capture(std::string(CAPTURES_DIR) + "/synthetic_dual_bus_basic.csv");

    MockBusIo hmi_io, main_io;
    RelayPolicy policy;
    policy.set_control_mode(atlantic_v5::ControlMode::BOOST);  // I2=1, I1=1
    Relay relay(hmi_io, main_io, policy);

    for (const auto &row : rows) {
      (row.channel == Channel::HMI ? hmi_io : main_io).queue(row.t_us, row.bytes);
      hmi_io.set_now(row.t_us);
      main_io.set_now(row.t_us);
      relay.poll(row.t_us);
    }

    CHECK(relay.stats().rewrites_applied == 1);

    // The capture's control frame: header+len 0164FF1403 03, original payload
    // 00 01 01 (I2=0,I1=1,heating=01). BOOST must yield I2=1,I1=1, heating
    // untouched, CRC recomputed over the new bytes.
    std::vector<uint8_t> expected = {0x01, 0x64, 0xFF, 0x14, 0x03, 0x03, 0x01, 0x01, 0x01, 0, 0};
    append_crc(expected);

    bool found = false;
    for (const auto &w : hmi_io.writes_) {
      if (w.size() >= 5 && w[0] == 0x01 && w[1] == 0x64 && w[2] == 0xFF && w[3] == 0x14 && w[4] == 0x03) {
        CHECK(w == expected);
        found = true;
      }
    }
    CHECK(found);
  }

  // --- Changing the control_mode select (RelayPolicy::set_control_mode,
  // wired from AtlanticV5Select::control()) changes the bytes the rewrite hook
  // emits, exactly per docs/protocol.md's control surface table — the host-side
  // stand-in for the hardware loopback test. Byte 2
  // (heating status, 0x01 in the capture) is always copied through regardless
  // of mode, and passthrough must leave the frame - and the rewrite counter -
  // untouched. ---
  {
    struct Case {
      atlantic_v5::ControlMode mode;
      uint8_t i2, i1;
      bool expect_rewrite;
    };
    const Case cases[] = {
        {atlantic_v5::ControlMode::PASSTHROUGH, 0x00, 0x01, false},  // original bytes, untouched
        {atlantic_v5::ControlMode::NORMAL, 0x00, 0x00, true},
        {atlantic_v5::ControlMode::EAGER, 0x00, 0x01, true},
        {atlantic_v5::ControlMode::OFF, 0x01, 0x00, true},
        {atlantic_v5::ControlMode::BOOST, 0x01, 0x01, true},
    };

    for (const auto &c : cases) {
      auto rows = load_capture(std::string(CAPTURES_DIR) + "/synthetic_dual_bus_basic.csv");
      MockBusIo hmi_io, main_io;
      RelayPolicy policy;
      policy.set_control_mode(c.mode);
      Relay relay(hmi_io, main_io, policy);

      for (const auto &row : rows) {
        (row.channel == Channel::HMI ? hmi_io : main_io).queue(row.t_us, row.bytes);
        hmi_io.set_now(row.t_us);
        main_io.set_now(row.t_us);
        relay.poll(row.t_us);
      }

      CHECK(relay.stats().rewrites_applied == (c.expect_rewrite ? 1u : 0u));

      std::vector<uint8_t> expected = {0x01, 0x64, 0xFF, 0x14, 0x03, 0x03, c.i2, c.i1, 0x01, 0, 0};
      append_crc(expected);

      bool found = false;
      for (const auto &w : hmi_io.writes_) {
        if (w.size() >= 5 && w[0] == 0x01 && w[1] == 0x64 && w[2] == 0xFF && w[3] == 0x14 && w[4] == 0x03) {
          CHECK(w == expected);
          found = true;
        }
      }
      CHECK(found);
    }
  }

  // --- reset_latency_stats (relay_latency_avg_us/max_us are reset
  // on read): zeroes only the latency fields, leaving the plain cumulative
  // counters (frames_relayed, rewrites_applied) untouched. ---
  {
    auto rows = load_capture(std::string(CAPTURES_DIR) + "/synthetic_dual_bus_basic.csv");
    MockBusIo hmi_io, main_io;
    RelayPolicy policy;
    Relay relay(hmi_io, main_io, policy);

    for (const auto &row : rows) {
      (row.channel == Channel::HMI ? hmi_io : main_io).queue(row.t_us, row.bytes);
      hmi_io.set_now(row.t_us);
      main_io.set_now(row.t_us);
      relay.poll(row.t_us);
    }
    CHECK(relay.stats().latency_samples == rows.size());
    uint32_t frames_relayed_before = relay.stats().frames_relayed;

    relay.reset_latency_stats();

    CHECK(relay.stats().latency_samples == 0);
    CHECK(relay.stats().latency_max_us == 0);
    CHECK(relay.stats().latency_total_us == 0);
    CHECK(relay.stats().frames_relayed == frames_relayed_before);  // untouched
  }

  // --- CRC gate: a frame with a bad CRC is counted but not forwarded by default,
  // and forwarded raw and unmodified under forward_bad_crc — where the rewrite
  // hook must still never touch it. ---
  {
    auto rows = load_capture(std::string(CAPTURES_DIR) + "/synthetic_dual_bus_basic.csv");
    // Corrupt one payload byte of the MAIN response to 0164FEB006 (row 1), breaking its CRC.
    std::vector<uint8_t> corrupted;
    for (auto &row : rows) {
      if (row.channel == Channel::MAIN && row.bytes.size() > 6 && row.bytes[0] == 0x01 && row.bytes[2] == 0xFE &&
          row.bytes[3] == 0xB0) {
        row.bytes[6] ^= 0xFF;
        corrupted = row.bytes;
        break;
      }
    }
    CHECK(!corrupted.empty());

    auto replay = [&rows](Relay &relay, MockBusIo &hmi_io, MockBusIo &main_io) {
      for (const auto &row : rows) {
        (row.channel == Channel::HMI ? hmi_io : main_io).queue(row.t_us, row.bytes);
        hmi_io.set_now(row.t_us);
        main_io.set_now(row.t_us);
        relay.poll(row.t_us);
      }
    };
    auto hmi_saw = [&corrupted](const MockBusIo &hmi_io) {
      for (const auto &w : hmi_io.writes_) {
        if (w == corrupted)
          return true;
      }
      return false;
    };

    {
      MockBusIo hmi_io, main_io;
      RelayPolicy policy;
      policy.set_control_mode(atlantic_v5::ControlMode::BOOST);
      Relay relay(hmi_io, main_io, policy);  // default: forward_bad_crc off

      replay(relay, hmi_io, main_io);

      CHECK(relay.main_stats().crc_errors == 1);
      CHECK(!hmi_saw(hmi_io));
      // Every other MAIN frame still relayed, so the gate is per frame, not a stall.
      CHECK(relay.main_stats().frames > 1);
      CHECK(relay.stats().frames_relayed == relay.hmi_stats().frames + relay.main_stats().frames - 1);
    }

    {
      MockBusIo hmi_io, main_io;
      RelayPolicy policy;
      policy.set_control_mode(atlantic_v5::ControlMode::BOOST);  // even active, must not touch this header
      Relay relay(hmi_io, main_io, policy,
                  Relay::Config{/*silence_us=*/4000, /*echo_drain_us=*/200, /*forward_bad_crc=*/true});

      replay(relay, hmi_io, main_io);

      CHECK(relay.main_stats().crc_errors == 1);
      CHECK(hmi_saw(hmi_io));
      CHECK(relay.stats().frames_relayed == relay.hmi_stats().frames + relay.main_stats().frames);
    }
  }

  // --- Echo suppression: bytes arriving on a side within
  // echo_drain_us of a write to that same side are our own echo — dropped, and
  // never mistaken for a new frame to relay back. The echo here is a complete,
  // CRC-valid frame, so without the window it would be relayed. ---
  {
    MockBusIo hmi_io, main_io;
    RelayPolicy policy;
    Relay relay(hmi_io, main_io, policy, Relay::Config{/*silence_us=*/4000, /*echo_drain_us=*/200});

    // A clean payload-less HMI request (header 0164006401, firmware version).
    std::vector<uint8_t> req = {0x01, 0x64, 0x00, 0x64, 0x01, 0, 0};
    append_crc(req);

    hmi_io.queue(1000, req);
    hmi_io.set_now(1000);
    main_io.set_now(1000);
    relay.poll(1000);

    CHECK(relay.stats().frames_relayed == 1);
    CHECK(main_io.writes_.size() == 1);
    CHECK(main_io.writes_[0] == req);

    // The transceiver echoes our own write back into main_io's RX, well inside
    // the 200us drain window.
    main_io.queue(1050, req);
    hmi_io.set_now(1050);
    main_io.set_now(1050);
    relay.poll(1050);

    CHECK(relay.stats().frames_relayed == 1);  // unchanged: the echo was not relayed
    CHECK(main_io.writes_.size() == 1);
    CHECK(hmi_io.writes_.empty());
  }

  // --- Echo window across the 32-bit microsecond wrap (~71.6 min of uptime):
  // echo_until_us is a timestamp in the same wrapping space as now_us, so the
  // comparison must be a signed difference. A plain `now_us >= echo_until_us`
  // leaves both sides gated off for a whole wrap period, and since nothing
  // refreshes echo_until_us without a forwarded frame, the relay never recovers. ---
  {
    MockBusIo hmi_io, main_io;
    RelayPolicy policy;
    Relay relay(hmi_io, main_io, policy, Relay::Config{/*silence_us=*/4000, /*echo_drain_us=*/200});

    const uint32_t before_wrap = 0xFFFFF000u;
    std::vector<uint8_t> req = {0x01, 0x64, 0x00, 0x64, 0x01, 0, 0};
    append_crc(req);

    hmi_io.queue(before_wrap, req);
    hmi_io.set_now(before_wrap);
    main_io.set_now(before_wrap);
    relay.poll(before_wrap);

    CHECK(relay.stats().frames_relayed == 1);
    CHECK(main_io.writes_.size() == 1);

    // Clock wraps; MAIN answers well after the 200us drain window.
    const uint32_t after_wrap = 50'000u;
    std::vector<uint8_t> answer = {0x01, 0x65, 0x00, 0x64, 0x01, 0, 0};
    append_crc(answer);

    main_io.queue(after_wrap, answer);
    hmi_io.set_now(after_wrap);
    main_io.set_now(after_wrap);
    relay.poll(after_wrap);

    CHECK(relay.stats().frames_relayed == 2);
    CHECK(hmi_io.writes_.size() == 1);
    CHECK(hmi_io.writes_[0] == answer);
  }

  // --- Raw capture piggyback: the capture sink sees
  // every chunk read from either side, tagged with the correct channel, including
  // the echoed chunk that echo accounting discards from framing, and is also
  // called with len == 0 so a sink-side silence backstop can fire. ---
  {
    auto rows = load_capture(std::string(CAPTURES_DIR) + "/synthetic_dual_bus_basic.csv");

    MockBusIo hmi_io, main_io;
    RelayPolicy policy;
    Relay relay(hmi_io, main_io, policy);

    struct Captured {
      Channel channel;
      std::vector<uint8_t> bytes;
    };
    std::vector<Captured> captured;
    relay.set_capture_sink(
        [](void *ctx, Channel channel, const uint8_t *data, size_t len, uint32_t /*t_us*/) {
          auto *out = static_cast<std::vector<Captured> *>(ctx);
          out->push_back({channel, std::vector<uint8_t>(data, data + len)});
        },
        &captured);

    for (const auto &row : rows) {
      (row.channel == Channel::HMI ? hmi_io : main_io).queue(row.t_us, row.bytes);
      hmi_io.set_now(row.t_us);
      main_io.set_now(row.t_us);
      relay.poll(row.t_us);
    }

    // Both sides are serviced on every poll, so the idle side reports an empty chunk.
    CHECK(captured.size() == rows.size() * 2);
    size_t empties = 0;
    std::vector<Captured> non_empty;
    for (const auto &c : captured) {
      if (c.bytes.empty())
        empties++;
      else
        non_empty.push_back(c);
    }
    CHECK(empties == rows.size());
    CHECK(non_empty.size() == rows.size());
    for (size_t i = 0; i < rows.size(); i++) {
      CHECK(non_empty[i].channel == rows[i].channel);
      CHECK(non_empty[i].bytes == rows[i].bytes);
    }
  }

  // --- Cross-thread handoff: the frame sink sees every completed
  // frame, tagged with its origin channel and reflecting any rewrite, and always
  // fires strictly after the corresponding write to the opposite side ("forward
  // first, enqueue second"). ---
  {
    auto rows = load_capture(std::string(CAPTURES_DIR) + "/synthetic_dual_bus_basic.csv");

    MockBusIo hmi_io, main_io;
    RelayPolicy policy;
    policy.set_control_mode(atlantic_v5::ControlMode::BOOST);
    Relay relay(hmi_io, main_io, policy);

    struct Event {
      Channel channel;
      std::vector<uint8_t> bytes;
      size_t writes_so_far;
      bool had_observed;
      uint8_t observed[atlantic_v5::OBSERVED_PAYLOAD_MAX];
    };
    std::vector<Event> events;
    struct Ctx {
      std::vector<Event> *events;
      MockBusIo *hmi_io;
      MockBusIo *main_io;
    } ctx{&events, &hmi_io, &main_io};
    relay.set_frame_sink(
        [](void *raw_ctx, Channel channel, const Frame &f, const uint8_t *observed, uint8_t observed_len,
           uint32_t /*t_us*/) {
          auto *c = static_cast<Ctx *>(raw_ctx);
          size_t writes = c->hmi_io->writes_.size() + c->main_io->writes_.size();
          Event ev{channel, std::vector<uint8_t>(f.raw(), f.raw() + f.raw_len()), writes, observed != nullptr, {}};
          if (observed != nullptr)
            std::memcpy(ev.observed, observed, observed_len);
          c->events->push_back(ev);
        },
        &ctx);

    for (const auto &row : rows) {
      (row.channel == Channel::HMI ? hmi_io : main_io).queue(row.t_us, row.bytes);
      hmi_io.set_now(row.t_us);
      main_io.set_now(row.t_us);
      relay.poll(row.t_us);
    }

    CHECK(events.size() == rows.size());
    for (size_t i = 0; i < rows.size(); i++) {
      // The write to the opposite side already happened by the time the sink runs.
      CHECK(events[i].writes_so_far == i + 1);
      CHECK(events[i].channel == rows[i].channel);
    }
    // The BOOST-rewritten control frame's event carries the rewritten bytes, not
    // the original ones. The header 0164FF1403 also appears as HMI's payload-less
    // (7-byte) poll request, which RelayPolicy never touches (payload_len() != 3)
    // — only the payload-bearing (11-byte) MAIN response is rewritten.
    bool found_rewritten_event = false;
    for (size_t i = 0; i < rows.size(); i++) {
      if (rows[i].bytes.size() > 7 && rows[i].bytes[0] == 0x01 && rows[i].bytes[1] == 0x64 &&
          rows[i].bytes[2] == 0xFF && rows[i].bytes[3] == 0x14 && rows[i].bytes[4] == 0x03) {
        CHECK(events[i].bytes != rows[i].bytes);
        // ADR 0002: the same event also carries the payload as received, so the
        // input entities can report the observed input rather than our own
        // injected {1, 1}. Bytes 6..8 of the raw row are that payload.
        CHECK(events[i].had_observed);
        CHECK(events[i].observed[0] == rows[i].bytes[6]);
        CHECK(events[i].observed[1] == rows[i].bytes[7]);
        CHECK(events[i].observed[2] == rows[i].bytes[8]);
        // Byte 2 is a status report, never a command: it survives the rewrite.
        CHECK(events[i].bytes[8] == rows[i].bytes[8]);
        found_rewritten_event = true;
      } else {
        // Nothing else is rewritten, so nothing else carries an observed payload.
        CHECK(!events[i].had_observed);
      }
    }
    CHECK(found_rewritten_event);
  }

  // --- ADR 0002: with a rewrite active, the wire gets the rewritten payload but
  // the decoder gets the observed one. Mirrors loop_mitm()'s exact sequence:
  // dump the forwarded frame, restore the observed payload, then decode. ---
  {
    MockBusIo hmi_io, main_io;
    RelayPolicy policy;
    policy.set_control_mode(atlantic_v5::ControlMode::BOOST);
    Relay relay(hmi_io, main_io, policy);

    struct Sunk {
      std::vector<uint8_t> forwarded;
      bool had_observed = false;
      uint8_t observed[atlantic_v5::OBSERVED_PAYLOAD_MAX]{};
      uint8_t observed_len = 0;
    } sunk;
    relay.set_frame_sink(
        [](void *ctx, Channel, const Frame &f, const uint8_t *observed, uint8_t observed_len, uint32_t) {
          auto *s = static_cast<Sunk *>(ctx);
          s->forwarded.assign(f.raw(), f.raw() + f.raw_len());
          s->had_observed = observed != nullptr;
          s->observed_len = observed_len;
          if (observed != nullptr)
            std::memcpy(s->observed, observed, observed_len);
        },
        &sunk);

    // MAIN's input-status response: both contacts open, compressor running.
    std::vector<uint8_t> frame{0x01, 0x64, 0xFF, 0x14, 0x03, 0x03, 0x00, 0x00, 0x01, 0x00, 0x00};
    append_crc(frame);
    main_io.queue(1000, frame);
    main_io.set_now(1000);
    hmi_io.set_now(1000);
    relay.poll(1000);

    // The wire sees BOOST: both inputs asserted, heating status copied through.
    CHECK(sunk.forwarded.size() == frame.size());
    CHECK(sunk.forwarded[6] == 0x01);
    CHECK(sunk.forwarded[7] == 0x01);
    CHECK(sunk.forwarded[8] == 0x01);
    CHECK(sunk.had_observed);
    CHECK(sunk.observed_len == 3);

    Frame f(Channel::MAIN, sunk.forwarded.data(), static_cast<uint8_t>(sunk.forwarded.size()));
    f.replace_payload(sunk.observed);
    CHECK(f.crc_valid());

    struct Seen {
      bool i2 = true, i1 = true, heating = false;
      bool got[3]{};
    } seen;
    atlantic_v5::Decoder decoder;
    decoder.decode(
        f,
        [](void *ctx, const atlantic_v5::DecodedValue &v) {
          auto *s = static_cast<Seen *>(ctx);
          if (v.id == atlantic_v5::ENT_INPUT_I2) {
            s->i2 = v.b;
            s->got[0] = true;
          } else if (v.id == atlantic_v5::ENT_INPUT_I1) {
            s->i1 = v.b;
            s->got[1] = true;
          } else if (v.id == atlantic_v5::ENT_HEATING_ACTIVE) {
            s->heating = v.b;
            s->got[2] = true;
          }
        },
        &seen);

    CHECK(seen.got[0] && seen.got[1] && seen.got[2]);
    // The appliance's real contacts, not the {1, 1} we injected.
    CHECK(!seen.i2);
    CHECK(!seen.i1);
    CHECK(seen.heating);
  }

  // --- PASSTHROUGH leaves both paths identical: nothing rewritten, so no
  // observed payload is carried and the forwarded frame is the received one. ---
  {
    MockBusIo hmi_io, main_io;
    RelayPolicy policy;  // defaults to PASSTHROUGH
    Relay relay(hmi_io, main_io, policy);

    struct Sunk {
      std::vector<uint8_t> forwarded;
      bool had_observed = false;
    } sunk;
    relay.set_frame_sink(
        [](void *ctx, Channel, const Frame &f, const uint8_t *observed, uint8_t, uint32_t) {
          auto *s = static_cast<Sunk *>(ctx);
          s->forwarded.assign(f.raw(), f.raw() + f.raw_len());
          s->had_observed = observed != nullptr;
        },
        &sunk);

    std::vector<uint8_t> frame{0x01, 0x64, 0xFF, 0x14, 0x03, 0x03, 0x00, 0x01, 0x01, 0x00, 0x00};
    append_crc(frame);
    main_io.queue(1000, frame);
    main_io.set_now(1000);
    hmi_io.set_now(1000);
    relay.poll(1000);

    CHECK(sunk.forwarded == frame);
    CHECK(!sunk.had_observed);
    CHECK(main_io.writes_.empty());
    CHECK(hmi_io.writes_.size() == 1);
  }

  // --- The rewrite hook reads payload byte 2 and writes three bytes back, so a
  // control frame that *declares* three payload bytes but was closed before
  // carrying them must be left alone and forwarded verbatim. The silence
  // backstop (assembler tick) can deliver exactly such a frame. ---
  {
    RelayPolicy policy;
    policy.set_control_mode(atlantic_v5::ControlMode::BOOST);

    std::vector<uint8_t> raw{0x01, 0x64, 0xFF, 0x14, 0x03, 0x03, 0x00, 0x00, 0x00};  // declares 3, carries 1
    append_crc(raw);
    Frame f(Channel::MAIN, raw.data(), static_cast<uint8_t>(raw.size()));
    CHECK(f.crc_valid());
    CHECK(f.payload_len() == 3);
    CHECK(f.buffered_payload_len() == 1);

    CHECK(!policy.apply(f));
    CHECK(!f.modified());
    CHECK(std::vector<uint8_t>(f.raw(), f.raw() + f.raw_len()) == raw);
  }

  // --- force_temperature: water colder than the Forced temperature is reported
  // as the default 55.00 degC. Nothing else in the frame changes, and the decoder
  // still yields what MAIN said. ---
  {
    MainToHmi bus;
    bus.policy.set_control_mode(ControlMode::FORCE_TEMPERATURE);
    CHECK(bus.send(temperatures_frame(4567)) == temperatures_frame(5500));
    CHECK(bus.relay.stats().rewrites_applied == 1);
    CHECK(bus.observed_len == 12);
    CHECK(bus.decoded_water == 45.67f);
  }

  // --- force_temperature never reports the water colder than it is: at or above
  // the Forced temperature the frame goes out as received and is not counted. ---
  for (int16_t water : {int16_t{5500}, int16_t{5501}, int16_t{6226}, int16_t{32767}}) {
    MainToHmi bus;
    bus.policy.set_control_mode(ControlMode::FORCE_TEMPERATURE);
    CHECK(bus.send(temperatures_frame(water)) == temperatures_frame(water));
    CHECK(bus.relay.stats().rewrites_applied == 0);
    CHECK(bus.observed_len == 0);
    CHECK(bus.decoded_water == static_cast<float>(water) / 100.0f);
  }

  // --- The comparison is signed: a negative water temperature is below the Forced
  // temperature, not a large unsigned value above it. ---
  {
    MainToHmi bus;
    bus.policy.set_control_mode(ControlMode::FORCE_TEMPERATURE);
    CHECK(bus.send(temperatures_frame(-250)) == temperatures_frame(5500));
    CHECK(bus.relay.stats().rewrites_applied == 1);
    CHECK(bus.observed_len == 12);
    CHECK(bus.decoded_water == -2.5f);
  }

  // --- force_temperature leaves a temperatures frame alone unless it is intact,
  // and never touches the water temperature min/max frame. Given to the policy
  // directly, since the relay drops or never closes some of these. ---
  {
    std::vector<uint8_t> bad_crc = temperatures_frame(4567);
    bad_crc.back() ^= 0xFF;
    // Declares 12 payload bytes, carries 4.
    std::vector<uint8_t> truncated{0x01, 0x64, 0xFE, 0xB0, 0x06, 0x0C, 0x11, 0xD7, 0x17, 0x70, 0x00, 0x00};
    append_crc(truncated);
    std::vector<uint8_t> too_short{0x01, 0x64, 0xFE, 0xB0, 0x06, 0x04, 0x11, 0xD7, 0x17, 0x70, 0x00, 0x00};
    append_crc(too_short);
    std::vector<uint8_t> too_long = temperatures_frame(4567);
    too_long[5] = 0x0E;
    too_long.insert(too_long.end(), {0x00, 0x00});
    append_crc(too_long);
    std::vector<uint8_t> request{0x01, 0x64, 0xFE, 0xB0, 0x06, 0x00, 0x00};
    append_crc(request);
    // Water temperature min 40.00, max 50.00.
    std::vector<uint8_t> minmax{0x01, 0x64, 0xFE, 0xBA, 0x03, 0x05, 0x00, 0x0F, 0xA0, 0x13, 0x88, 0x00, 0x00};
    append_crc(minmax);

    RelayPolicy policy;
    policy.set_control_mode(ControlMode::FORCE_TEMPERATURE);
    for (const auto &raw : {bad_crc, truncated, too_short, too_long, request, minmax}) {
      Frame f(Channel::MAIN, raw.data(), static_cast<uint8_t>(raw.size()));
      CHECK(!policy.apply(f));
      CHECK(!f.modified());
      CHECK(std::vector<uint8_t>(f.raw(), f.raw() + f.raw_len()) == raw);
    }
  }

  // --- Each control mode rewrites at most one of the two frames:
  // force_temperature leaves the input-status frame alone, every other mode leaves
  // the temperatures frame alone. ---
  {
    std::vector<uint8_t> inputs{0x01, 0x64, 0xFF, 0x14, 0x03, 0x03, 0x01, 0x00, 0x01, 0x00, 0x00};
    append_crc(inputs);
    MainToHmi bus;
    bus.policy.set_control_mode(ControlMode::FORCE_TEMPERATURE);
    CHECK(bus.send(inputs) == inputs);
    CHECK(bus.relay.stats().rewrites_applied == 0);

    for (ControlMode mode : {ControlMode::PASSTHROUGH, ControlMode::NORMAL, ControlMode::EAGER, ControlMode::OFF,
                             ControlMode::BOOST}) {
      bus.policy.set_control_mode(mode);
      CHECK(bus.send(temperatures_frame(4567)) == temperatures_frame(4567));
      CHECK(bus.relay.stats().rewrites_applied == 0);
    }
  }

  // --- The Forced temperature is clamped to 40.00 .. 59.00 degC, whoever sets it. ---
  {
    struct Case {
      int16_t set, reported;
    };
    const Case cases[] = {{4000, 4000}, {5250, 5250},  {5900, 5900},   {3999, 4000},
                          {5901, 5900}, {-250, 4000}, {32767, 5900}, {-32768, 4000}};
    for (const auto &c : cases) {
      MainToHmi bus;
      bus.policy.set_control_mode(ControlMode::FORCE_TEMPERATURE);
      bus.policy.set_forced_temperature(c.set);
      CHECK(bus.send(temperatures_frame(1000)) == temperatures_frame(c.reported));
      CHECK(bus.decoded_water == 10.0f);
    }
  }

  // --- A new Forced temperature or control mode applies from the next
  // temperatures frame. ---
  {
    MainToHmi bus;
    const auto real = temperatures_frame(4567);
    bus.policy.set_forced_temperature(5000);
    CHECK(bus.send(real) == real);  // passthrough: the value alone does nothing
    bus.policy.set_control_mode(ControlMode::FORCE_TEMPERATURE);
    CHECK(bus.send(real) == temperatures_frame(5000));
    bus.policy.set_forced_temperature(5800);
    CHECK(bus.send(real) == temperatures_frame(5800));
    bus.policy.set_forced_temperature(4500);
    CHECK(bus.send(real) == real);  // now below the real temperature
    bus.policy.set_forced_temperature(5800);
    bus.policy.set_control_mode(ControlMode::PASSTHROUGH);
    CHECK(bus.send(real) == real);
    CHECK(bus.relay.stats().rewrites_applied == 2);
    CHECK(bus.relay.stats().frames_relayed == 5);
  }

  TEST_MAIN_RETURN();
}
