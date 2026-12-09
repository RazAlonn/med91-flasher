#include "catalog.hpp"
#include "diag.hpp"
#include "faults.hpp"
#include "sim/firmware_ecu.hpp"
#include "sim/frame_tap.hpp"
#include "sim/virtual_clock.hpp"
#include "transport.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

namespace {

using med9::Bytes;
using med9::ChannelInfo;
using med9::Error;
using med9::ErrorKind;
using med9::Result;
using med9::Transport;
using med9::VoltageReading;

// Scripted mock Transport for deterministic fault-code, freeze-frame, and clear/re-read tests.
class ScriptedFaultTransport final : public Transport {
public:
    Result<ChannelInfo> channel_setup() override {
        ++channel_setup_calls;
        if (device_open_fail) {
            return Error::device_open("mock: cable not connected");
        }
        if (link_failures_remaining > 0U) {
            --link_failures_remaining;
            return Error::link("mock: ECU not responding");
        }
        ++generation;
        return ChannelInfo{0x740U, 0x300U, generation};
    }

    Bytes send(std::span<const std::uint8_t> kwp_msg) override {
        sent_frames.emplace_back(kwp_msg.begin(), kwp_msg.end());
        if (send_replies.empty()) {
            return {};
        }
        Bytes reply = std::move(send_replies.front());
        send_replies.pop_front();
        return reply;
    }

    Bytes recv() override {
        ++recv_calls;
        if (recv_replies.empty()) {
            return {};
        }
        Bytes reply = std::move(recv_replies.front());
        recv_replies.pop_front();
        return reply;
    }

    void keep_alive() override { ++keep_alive_calls; }
    void set_fast_poll(bool /*on*/) override {}
    VoltageReading read_voltage() override { return VoltageReading::from_millivolts(12400U); }
    void close() noexcept override {}

    bool device_open_fail = false;
    std::uint32_t link_failures_remaining = 0U;
    std::uint32_t channel_setup_calls = 0U;
    std::uint32_t generation = 0U;
    std::uint32_t recv_calls = 0U;
    std::uint32_t keep_alive_calls = 0U;
    std::vector<Bytes> sent_frames;
    std::deque<Bytes> send_replies;
    std::deque<Bytes> recv_replies;
};

std::size_t count_occurrences(const std::string& haystack, const std::string& needle) {
    std::size_t count = 0U;
    std::size_t pos = 0U;
    while ((pos = haystack.find(needle, pos)) != std::string::npos) {
        ++count;
        pos += needle.size();
    }
    return count;
}

} // namespace

TEST_CASE("Fault code request frames match KWP2000 MED9.1 wire specification") {
    const auto read_req = med9::faults::read_faults_request();
    CHECK(read_req == std::array<std::uint8_t, 4>{0x18U, 0x00U, 0xFFU, 0x00U});

    const auto ff_req = med9::faults::freeze_frame_request(0x3019U);
    CHECK(ff_req == std::array<std::uint8_t, 5>{0x12U, 0x00U, 0x04U, 0x30U, 0x19U});
}

TEST_CASE("DTC entry decode maps top-2-bit SAE prefix, decimal VAG code, and 8-bit status") {
    const auto p = med9::faults::decode_fault_entry(0x04U, 0x20U, 0x00U);
    CHECK(p.code == 0x0420U);
    CHECK(p.sae_code == "P0420");
    CHECK(p.vag_code == "01056");
    CHECK(p.status_bits == "00000000");

    CHECK(med9::faults::decode_fault_entry(0x40U, 0x00U, 0x00U).sae_code == "C0000");
    CHECK(med9::faults::decode_fault_entry(0x80U, 0x01U, 0x00U).sae_code == "B0001");
    CHECK(med9::faults::decode_fault_entry(0xC0U, 0x10U, 0x00U).sae_code == "U0010");

    // 0x020E = 526 ("00526 Brake Light Switch")
    const auto brake = med9::faults::decode_fault_entry(0x02U, 0x0EU, 0x20U);
    CHECK(brake.code == 0x020EU);
    CHECK(brake.sae_code == "P020E");
    CHECK(brake.vag_code == "00526");
    CHECK(brake.status_bits == "00100000");

    // Status MSB->LSB bit ordering
    CHECK(med9::faults::decode_fault_entry(0x00U, 0x00U, 0xA5U).status_bits == "10100101");
}

TEST_CASE("parse_faults_reply decodes real capture P3019 with count byte and enriches from catalog") {
    // Capture-proven reply: `58 01 30 19 64` -> count=1, P3019, status 0x64 (NOT old P0130 bug).
    const std::array<std::uint8_t, 5> frame = {0x58U, 0x01U, 0x30U, 0x19U, 0x64U};
    const auto parsed = med9::faults::parse_faults_reply(frame);
    REQUIRE(parsed.ok());
    REQUIRE(parsed.value().size() == 1U);

    const auto& d = parsed.value()[0U];
    CHECK(d.code == 0x3019U);
    CHECK(d.sae_code == "P3019");
    CHECK(d.sae_code != "P0130");
    CHECK(d.vag_code == "12313");
    CHECK(d.status == 0x64U);
    CHECK(d.status_bits == "01100100");
    CHECK(d.description.empty());

    // Verify catalog enrichment against real staged data/fault_codes.json (code16 + 100000).
    const auto cat_res = med9::diag::DiagCatalog::load(std::filesystem::path{MED9_SOURCE_DIR "/data"});
    REQUIRE(cat_res.ok());
    const auto& cat = cat_res.value();

    // P0130 = 0x0130 = 304 -> fault_codes.json[100304] (engine SAE namespace, NOT raw 304)
    const std::array<std::uint8_t, 8> two_dtcs = {
        0x58U, 0x02U, 0x01U, 0x30U, 0x20U, 0x04U, 0x20U, 0x21U,
    };
    const auto enriched = med9::faults::parse_faults_reply(two_dtcs, &cat);
    REQUIRE(enriched.ok());
    REQUIRE(enriched.value().size() == 2U);
    CHECK(enriched.value()[0U].sae_code == "P0130");
    CHECK(!enriched.value()[0U].description.empty());
    CHECK(enriched.value()[0U].description.find("Oxygen") != std::string::npos);
    CHECK(enriched.value()[1U].sae_code == "P0420");
    CHECK(!enriched.value()[1U].description.empty());
}

TEST_CASE("parse_faults_reply handles no-faults sentinel, bare 58, truncation, and errors") {
    // Healthy ECU: count=1 with FF FF 88 sentinel -> empty list
    const std::array<std::uint8_t, 5> sentinel = {0x58U, 0x01U, 0xFFU, 0xFFU, 0x88U};
    const auto r_sentinel = med9::faults::parse_faults_reply(sentinel);
    REQUIRE(r_sentinel.ok());
    CHECK(r_sentinel.value().empty());

    // Healthy ECU: count=0 -> empty list
    const std::array<std::uint8_t, 2> zero_cnt = {0x58U, 0x00U};
    const auto r_zero = med9::faults::parse_faults_reply(zero_cnt);
    REQUIRE(r_zero.ok());
    CHECK(r_zero.value().empty());

    // Bare 0x58 -> empty list
    const std::array<std::uint8_t, 1> bare = {0x58U};
    const auto r_bare = med9::faults::parse_faults_reply(bare);
    REQUIRE(r_bare.ok());
    CHECK(r_bare.value().empty());

    // Trailing partial byte ignored
    const std::array<std::uint8_t, 6> trailing = {0x58U, 0x01U, 0x04U, 0x20U, 0x21U, 0x99U};
    const auto r_trailing = med9::faults::parse_faults_reply(trailing);
    REQUIRE(r_trailing.ok());
    REQUIRE(r_trailing.value().size() == 1U);
    CHECK(r_trailing.value()[0U].sae_code == "P0420");

    // Count larger than buffer is safely capped
    const std::array<std::uint8_t, 5> overcount = {0x58U, 0x09U, 0x04U, 0x20U, 0x21U};
    const auto r_overcount = med9::faults::parse_faults_reply(overcount);
    REQUIRE(r_overcount.ok());
    REQUIRE(r_overcount.value().size() == 1U);
    CHECK(r_overcount.value()[0U].sae_code == "P0420");

    // Non-0x58 replies rejected
    const std::array<std::uint8_t, 3> nrc = {0x7FU, 0x18U, 0x11U};
    const auto r_nrc = med9::faults::parse_faults_reply(nrc);
    REQUIRE(!r_nrc.ok());
    CHECK(r_nrc.error().kind == ErrorKind::Protocol);

    const auto r_empty = med9::faults::parse_faults_reply({});
    REQUIRE(!r_empty.ok());
    CHECK(r_empty.error().kind == ErrorKind::Protocol);
}

TEST_CASE("parse_freeze_frame and format_freeze_frame match real P3019 capture byte-for-byte") {
    const auto parsed = med9::faults::parse_freeze_frame(med9::test::kFreezeFrameP3019);
    REQUIRE(parsed.ok());
    const auto& ff = parsed.value();

    CHECK(ff.status == 0x64U);
    CHECK(ff.status_bits == "01100100");
    CHECK(ff.priority == 2U);
    CHECK(ff.frequency == 2U);
    CHECK(ff.reset_counter == 255U);
    CHECK(ff.mileage_km == 154737U);
    CHECK(ff.time_indication == 0U);
    CHECK(ff.date == "2000.00.00");
    CHECK(ff.time == "18:57:30");
    CHECK(ff.code16 == 0x3019U);
    REQUIRE(ff.measurements.size() == 7U);

    CHECK(ff.measurements[0U].label == "RPM");
    CHECK(std::fabs(ff.measurements[0U].field.value - 1007.0) < 1e-6);
    CHECK(ff.measurements[1U].label == "Load");
    CHECK(ff.measurements[2U].label == "Speed");
    CHECK(std::fabs(ff.measurements[2U].field.value - 0.0) < 1e-6);
    CHECK(ff.measurements[3U].label == "Temperature");
    CHECK(std::fabs(ff.measurements[3U].field.value - 27.0) < 1e-6);
    CHECK(ff.measurements[4U].label == "Temperature");
    CHECK(std::fabs(ff.measurements[4U].field.value - 30.0) < 1e-6);
    CHECK(ff.measurements[5U].label == "Absolute Pres.");
    CHECK(std::fabs(ff.measurements[5U].field.value - 930.0) < 1e-6);
    CHECK(ff.measurements[6U].label == "Voltage");
    CHECK(std::fabs(ff.measurements[6U].field.value - 11.049) < 1e-6);

    const std::string text = med9::faults::format_freeze_frame(ff);
    CHECK(count_occurrences(text, "Freeze Frame:") == 2U);
    CHECK(text.find("    Fault Status: 01100100\n") != std::string::npos);
    CHECK(text.find("    Fault Priority: 2\n") != std::string::npos);
    CHECK(text.find("    Fault Frequency: 2\n") != std::string::npos);
    CHECK(text.find("    Reset counter: 255\n") != std::string::npos);
    CHECK(text.find("    Mileage: 154737 km\n") != std::string::npos);
    CHECK(text.find("    Time Indication: 0\n") != std::string::npos);
    CHECK(text.find("    Date: 2000.00.00\n") != std::string::npos);
    CHECK(text.find("    Time: 18:57:30\n") != std::string::npos);
    CHECK(text.find("    RPM: 1007 /min\n") != std::string::npos);
    CHECK(text.find("    Load: 41.2 %\n") != std::string::npos);
    CHECK(text.find("    Speed: 0.0 km/h\n") != std::string::npos);
    CHECK(text.find("    Temperature: 27.0°C\n") != std::string::npos);
    CHECK(text.find("    Temperature: 30.0°C\n") != std::string::npos);
    CHECK(text.find("    Absolute Pres.: 930.0 mbar\n") != std::string::npos);
    CHECK(text.find("    Voltage: 11.049 V\n") != std::string::npos);
}

TEST_CASE("parse_freeze_frame decodes non-zero FAT date/time and minimal 20-byte frame") {
    // 20-byte minimal valid freeze frame (0 measurements):
    // date: year=2026 (26<<9), month=6 (6<<5), day=19 -> 0x34D3
    // time: 0x013D2E -> 19:52:46 (from real car capture)
    const std::array<std::uint8_t, 20> minimal = {
        0x52U, 0x00U, 0x6CU, 0x01U,
        0x60U, 0x01U, 0x03U, 0x40U,
        0x01U, 0x23U, 0x45U,
        0x01U,
        0x34U, 0xD3U,
        0x01U, 0x3DU, 0x2EU,
        0x04U, 0x04U, 0x20U,
    };
    const auto parsed = med9::faults::parse_freeze_frame(minimal);
    REQUIRE(parsed.ok());
    const auto& ff = parsed.value();
    CHECK(ff.mileage_km == 0x012345U);
    CHECK(ff.time_indication == 1U);
    CHECK(ff.date == "2026.06.19");
    CHECK(ff.time == "19:52:46");
    CHECK(ff.code16 == 0x0420U);
    CHECK(ff.measurements.empty());

    // Zero measurements -> only one "Freeze Frame:" metadata block
    const std::string text = med9::faults::format_freeze_frame(ff);
    CHECK(count_occurrences(text, "Freeze Frame:") == 1U);
}

TEST_CASE("parse_freeze_frame fails closed on malformed or truncated replies") {
    // Empty
    CHECK(!med9::faults::parse_freeze_frame({}).ok());

    // Wrong SID
    Bytes wrong_sid(med9::test::kFreezeFrameP3019.begin(), med9::test::kFreezeFrameP3019.end());
    wrong_sid[0U] = 0x51U;
    CHECK(!med9::faults::parse_freeze_frame(wrong_sid).ok());

    // Shorter than 20 bytes
    const std::span<const std::uint8_t> too_short{med9::test::kFreezeFrameP3019.data(), 19U};
    CHECK(!med9::faults::parse_freeze_frame(too_short).ok());

    // Missing 0x04 snapshot terminator marker at len - 3
    Bytes bad_marker(med9::test::kFreezeFrameP3019.begin(), med9::test::kFreezeFrameP3019.end());
    bad_marker[bad_marker.size() - 3U] = 0x05U;
    const auto err_res = med9::faults::parse_freeze_frame(bad_marker);
    REQUIRE(!err_res.ok());
    CHECK(err_res.error().kind == ErrorKind::Protocol);
    CHECK(err_res.error().message.find("0x04") != std::string::npos);
}

TEST_CASE("clear_faults_and_reread sends 14 FF 00 -> 54 (with 0x78 pending) then atomic 18 00 FF 00") {
    ScriptedFaultTransport tx;
    med9::test::VirtualClock clk;
    med9::diag::DiagSession session(tx, clk);

    // Real MED9.1 wire sequence: `14 FF 00` -> `7F 14 78` (responsePending) -> `54 FF 00`,
    // immediately followed by `18 00 FF 00` -> `58 01 FF FF 88` (no faults).
    tx.send_replies.push_back(Bytes{0x7FU, 0x14U, 0x78U});
    tx.recv_replies.push_back(Bytes{0x54U, 0xFFU, 0x00U});
    tx.send_replies.push_back(Bytes{0x58U, 0x01U, 0xFFU, 0xFFU, 0x88U});

    const auto res = med9::faults::clear_faults_and_reread(session);
    REQUIRE(res.ok());
    const auto& report = res.value();
    CHECK(report.cleared);
    CHECK(report.reread_ok);
    CHECK(report.remaining.empty());
    CHECK(report.reread_error.empty());

    // Verify exact wire order on a single channel setup: 14 FF 00, then 18 00 FF 00.
    CHECK(tx.channel_setup_calls == 1U);
    REQUIRE(tx.sent_frames.size() == 2U);
    CHECK(tx.sent_frames[0U] == Bytes{0x14U, 0xFFU, 0x00U});
    CHECK(tx.sent_frames[1U] == Bytes{0x18U, 0x00U, 0xFFU, 0x00U});
    CHECK(tx.recv_calls == 1U);
}

TEST_CASE("clear_faults_and_reread reports persistent faults returned by atomic re-read") {
    const auto cat_res = med9::diag::DiagCatalog::load(std::filesystem::path{MED9_SOURCE_DIR "/data"});
    REQUIRE(cat_res.ok());

    ScriptedFaultTransport tx;
    med9::test::VirtualClock clk;
    med9::diag::DiagSession session(tx, clk);

    tx.send_replies.push_back(Bytes{0x54U, 0xFFU, 0x00U});
    tx.send_replies.push_back(Bytes{0x58U, 0x01U, 0x04U, 0x20U, 0x21U});

    const auto res = med9::faults::clear_faults_and_reread(session, &cat_res.value());
    REQUIRE(res.ok());
    const auto& report = res.value();
    CHECK(report.cleared);
    CHECK(report.reread_ok);
    CHECK(report.reread_error.empty());
    REQUIRE(report.remaining.size() == 1U);
    CHECK(report.remaining[0U].sae_code == "P0420");
    CHECK(!report.remaining[0U].description.empty());
}

TEST_CASE("clear_faults_and_reread marks reread_ok=false when immediate re-read fails") {
    SUBCASE("Re-read drops / times out after 54") {
        ScriptedFaultTransport tx;
        med9::test::VirtualClock clk;
        med9::diag::DiagSession session(tx, clk);

        tx.send_replies.push_back(Bytes{0x54U});
        tx.send_replies.push_back(Bytes{}); // no reply on re-read

        const auto res = med9::faults::clear_faults_and_reread(session);
        REQUIRE(res.ok());
        CHECK(res.value().cleared);
        CHECK(!res.value().reread_ok);
        CHECK(res.value().remaining.empty());
        CHECK(!res.value().reread_error.empty());
    }

    SUBCASE("Re-read returns NRC after 54") {
        ScriptedFaultTransport tx;
        med9::test::VirtualClock clk;
        med9::diag::DiagSession session(tx, clk);

        tx.send_replies.push_back(Bytes{0x54U});
        tx.send_replies.push_back(Bytes{0x7FU, 0x18U, 0x22U});

        const auto res = med9::faults::clear_faults_and_reread(session);
        REQUIRE(res.ok());
        CHECK(res.value().cleared);
        CHECK(!res.value().reread_ok);
        CHECK(res.value().remaining.empty());
        CHECK(!res.value().reread_error.empty());
    }
}

TEST_CASE("clear_faults_and_reread returns Error without re-read if clear or link fails") {
    SUBCASE("NRC on 14 FF 00") {
        ScriptedFaultTransport tx;
        med9::test::VirtualClock clk;
        med9::diag::DiagSession session(tx, clk);

        tx.send_replies.push_back(Bytes{0x7FU, 0x14U, 0x22U});

        const auto res = med9::faults::clear_faults_and_reread(session);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == ErrorKind::Protocol);
        REQUIRE(tx.sent_frames.size() == 1U);
        CHECK(tx.sent_frames[0U] == Bytes{0x14U, 0xFFU, 0x00U});
    }

    SUBCASE("DeviceOpen fails fast with zero retries and zero KWP sends") {
        ScriptedFaultTransport tx;
        tx.device_open_fail = true;
        med9::test::VirtualClock clk;
        med9::diag::DiagSession session(tx, clk);

        const auto res = med9::faults::clear_faults_and_reread(session);
        REQUIRE(!res.ok());
        CHECK(res.error().kind == ErrorKind::DeviceOpen);
        CHECK(tx.channel_setup_calls == 1U);
        CHECK(tx.sent_frames.empty());
    }
}

TEST_CASE("FirmwareEcu end-to-end: read_faults, read_freeze_frame, and clear stay in default session") {
    med9::test::FirmwareEcu ecu;
    med9::test::FrameTap tap(ecu);
    med9::test::VirtualClock clk;
    med9::diag::DiagSession session(tap, clk);

    // 1. Read faults
    const auto faults_res = med9::faults::read_faults(session);
    REQUIRE(faults_res.ok());
    REQUIRE(faults_res.value().size() == 2U);
    CHECK(faults_res.value()[0U].sae_code == "P0420");
    CHECK(faults_res.value()[1U].sae_code == "P0130");

    // 2. Read freeze frame for P3019
    const auto ff_res = med9::faults::read_freeze_frame(session, 0x3019U);
    REQUIRE(ff_res.ok());
    CHECK(ff_res.value().code16 == 0x3019U);
    CHECK(ff_res.value().mileage_km == 154737U);

    // Unknown freeze frame -> NRC 0x31 -> Protocol error
    const auto missing_ff = med9::faults::read_freeze_frame(session, 0x0420U);
    REQUIRE(!missing_ff.ok());
    CHECK(missing_ff.error().kind == ErrorKind::Protocol);

    // 3. Clear & atomic re-read (FirmwareEcu keeps its two simulated DTCs on re-read)
    const auto clear_res = med9::faults::clear_faults_and_reread(session);
    REQUIRE(clear_res.ok());
    CHECK(clear_res.value().cleared);
    CHECK(clear_res.value().reread_ok);
    CHECK(clear_res.value().remaining.size() == 2U);

    // Default session invariant: zero 10 85, zero 27 security access, zero 83 fast timing,
    // and simulator never entered programming engine.
    CHECK(!ecu.in_programming_engine());
    for (const auto& frame : tap.sent) {
        REQUIRE(!frame.empty());
        CHECK(frame[0U] != 0x10U);
        CHECK(frame[0U] != 0x27U);
        CHECK(frame[0U] != 0x83U);
    }
}

TEST_CASE("Fault ops advance DiagSession channel generation so sticky Fast Timing re-applies on measuring") {
    med9::test::FirmwareEcu ecu;
    med9::test::FrameTap tap(ecu);
    med9::test::VirtualClock clk;
    med9::diag::DiagSession session(tap, clk);

    const auto ft = session.enable_fast_timing();
    REQUIRE(ft.ok());
    CHECK(ft.value() == med9::diag::FastTimingStatus::Engaged);
    const std::uint32_t gen_before = session.channel_generation();

    // Reading faults rebuilds the TP2.0 channel, bumping channel_generation.
    const auto faults_res = med9::faults::read_faults(session);
    REQUIRE(faults_res.ok());
    CHECK(session.channel_generation() > gen_before);

    // Next measuring batch must detect the new generation and re-send 0x83 Fast Timing.
    const std::size_t frames_before_meas = tap.sent.size();
    const std::array<std::uint8_t, 1> groups = {1U};
    const auto meas = session.read_measuring_blocks(groups);
    REQUIRE(meas.ok());
    REQUIRE(meas.value().size() == 1U);

    bool saw_83_03 = false;
    for (std::size_t i = frames_before_meas; i < tap.sent.size(); ++i) {
        const auto& f = tap.sent[i];
        if (f.size() >= 2U && f[0U] == 0x83U && f[1U] == 0x03U) {
            saw_83_03 = true;
        }
    }
    CHECK(saw_83_03);
}
