#include "flasher.hpp"
#include "protocol.hpp"
#include "sim/firmware_ecu.hpp"
#include "sim/frame_tap.hpp"
#include "sim/virtual_clock.hpp"

#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

std::uint32_t read_u24_be(std::span<const std::uint8_t> msg, std::size_t off) {
    return (static_cast<std::uint32_t>(msg[off]) << 16U) |
           (static_cast<std::uint32_t>(msg[off + 1U]) << 8U) |
           static_cast<std::uint32_t>(msg[off + 2U]);
}

std::string format_crc32_upper(std::uint32_t v) {
    char buf[16] = {};
    std::snprintf(buf, sizeof(buf), "%08X", static_cast<unsigned int>(v));
    return std::string{buf};
}

} // namespace

TEST_CASE("flash_cal 0x34 download size and 0x31 C4 erase span are byte-correct") {
    const med9::Bytes bin = med9::test::make_valid_bin();
    auto cal = med9::flash::prepare_cal(bin);
    REQUIRE(cal.ok());

    med9::test::FirmwareEcu ecu;
    med9::test::FrameTap tap(ecu);
    med9::test::VirtualClock clk;
    med9::flash::Med9Flasher f(tap, clk);

    const auto verdict = f.flash_cal(std::move(cal).value(), "FLASH");
    REQUIRE(verdict.ok());
    CHECK(verdict.value() == med9::flash::FlashVerdict::Confirmed);

    // 0x34 RequestDownload: 34 <addr24=1C0000> <fmt=11> <size24=030000>
    const med9::Bytes* dl = nullptr;
    for (const med9::Bytes& m : tap.sent) {
        if (!m.empty() && m.at(0) == 0x34U) {
            dl = &m;
            break;
        }
    }
    REQUIRE(dl != nullptr);
    REQUIRE(dl->size() == 8U);
    CHECK(read_u24_be(*dl, 1U) == 0x1C0000U);
    CHECK(dl->at(4) == 0x11U);
    CHECK(read_u24_be(*dl, 5U) == 0x030000U);

    // 0x31 C4 Erase: start = 0x1C0000, inclusive end = 0x1EFFFF (span == write span).
    const med9::Bytes* er = nullptr;
    for (const med9::Bytes& m : tap.sent) {
        if (m.size() >= 8U && m.at(0) == 0x31U && m.at(1) == 0xC4U) {
            er = &m;
            break;
        }
    }
    REQUIRE(er != nullptr);
    CHECK(read_u24_be(*er, 2U) == 0x1C0000U);
    CHECK(read_u24_be(*er, 5U) == 0x1EFFFFU);

    // Blast-radius check: every 31 C4, 31 C5, and 34 address stays inside 0x1C0000..=0x1EFFFF.
    auto in_cal = [](std::uint32_t addr) {
        return addr >= 0x1C0000U && addr <= 0x1EFFFFU;
    };
    for (const med9::Bytes& m : tap.sent) {
        if (m.size() >= 8U && m.at(0) == 0x31U && (m.at(1) == 0xC4U || m.at(1) == 0xC5U)) {
            CHECK(in_cal(read_u24_be(m, 2U)));
            CHECK(in_cal(read_u24_be(m, 5U)));
        }
        if (m.size() >= 4U && m.at(0) == 0x34U) {
            CHECK(in_cal(read_u24_be(m, 1U)));
        }
    }
}

TEST_CASE("flash_cal wire stream matches exact 851-frame / E9F410E9 pin") {
    const med9::Bytes bin = med9::test::make_valid_bin();
    auto cal = med9::flash::prepare_cal(bin);
    REQUIRE(cal.ok());

    med9::test::FirmwareEcu ecu;
    med9::test::FrameTap tap(ecu);
    med9::test::VirtualClock clk;
    med9::flash::Med9Flasher f(tap, clk);

    const auto verdict = f.flash_cal(std::move(cal).value(), "FLASH");
    REQUIRE(verdict.ok());
    CHECK(verdict.value() == med9::flash::FlashVerdict::Confirmed);

    med9::Bytes stream;
    std::size_t transfer_frames = 0U;
    std::size_t transfer_payload_bytes = 0U;
    for (const med9::Bytes& m : tap.sent) {
        med9::proto::append_be16(stream, static_cast<std::uint16_t>(m.size()));
        stream.insert(stream.end(), m.begin(), m.end());
        if (!m.empty() && m.at(0) == 0x36U) {
            ++transfer_frames;
            transfer_payload_bytes += (m.size() - 1U);
        }
    }

    CHECK(tap.sent.size() == 851U);
    CHECK(transfer_frames == 820U);
    CHECK(transfer_payload_bytes == 196641U);
    CHECK(format_crc32_upper(med9::proto::crc32(stream)) == "E9F410E9");
}

TEST_CASE("Fast Timing (0x83) prior to flash does not alter the 851-frame flash stream") {
    const med9::Bytes bin = med9::test::make_valid_bin();

    // Run A: plain flash.
    auto cal_a = med9::flash::prepare_cal(bin);
    REQUIRE(cal_a.ok());
    med9::test::FirmwareEcu ecu_a;
    med9::test::FrameTap tap_a(ecu_a);
    med9::test::VirtualClock clk_a;
    med9::flash::Med9Flasher fa(tap_a, clk_a);
    REQUIRE(fa.flash_cal(std::move(cal_a).value(), "FLASH").ok());

    // Run B: run AccessTimingParameters (83 00 -> 83 03) on the transport before flash_cal.
    auto cal_b = med9::flash::prepare_cal(bin);
    REQUIRE(cal_b.ok());
    med9::test::FirmwareEcu ecu_b;
    med9::test::FrameTap tap_b(ecu_b);
    med9::test::VirtualClock clk_b;
    REQUIRE(tap_b.channel_setup().ok());
    const med9::Bytes limits = tap_b.send(med9::proto::f_access_timing_read_limits());
    REQUIRE(limits.size() > 2U);
    CHECK(limits.at(0) == 0xC3U);
    const med9::Bytes set_ack = tap_b.send(
        med9::proto::f_access_timing_set(std::span<const std::uint8_t>{limits}.subspan(2U)));
    CHECK(set_ack == med9::Bytes{0xC3U, 0x03U});

    med9::flash::Med9Flasher fb(tap_b, clk_b);
    REQUIRE(fb.flash_cal(std::move(cal_b).value(), "FLASH").ok());

    // Filter out the pre-flash 0x83 frames; flash_cal itself must emit zero 0x83 frames
    // and an identical 851-frame byte stream.
    std::vector<med9::Bytes> stream_b_no_83;
    std::size_t count_83 = 0U;
    for (const med9::Bytes& m : tap_b.sent) {
        if (!m.empty() && m.at(0) == 0x83U) {
            ++count_83;
        } else {
            stream_b_no_83.push_back(m);
        }
    }
    CHECK(count_83 == 2U);
    CHECK(stream_b_no_83 == tap_a.sent);
}
