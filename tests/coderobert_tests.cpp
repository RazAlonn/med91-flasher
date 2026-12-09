#include "flash/private/coderobert.hpp"
#include "flash/private/wire.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace {

std::string to_hex(std::span<const std::uint8_t> data) {
    std::string out;
    out.reserve(data.size() * 2U);
    constexpr char kHex[] = "0123456789abcdef";
    for (const std::uint8_t b : data) {
        out.push_back(kHex[(b >> 4U) & 0x0FU]);
        out.push_back(kHex[b & 0x0FU]);
    }
    return out;
}

} // namespace

TEST_CASE("SA2 key matches known test vectors and is deterministic") {
    namespace wire = med9::flash::wire;
    CHECK(wire::sa2_key(0x11223344U) == 0x9B3CD3F8U);
    CHECK(wire::sa2_key(0x12345678U) == wire::sa2_key(0x12345678U));
    CHECK(wire::sa2_key(0x00000000U) == 0x00000000U);
}

TEST_CASE("Private flash KWP2000 frame encoders match known vectors") {
    namespace wire = med9::flash::wire;

    CHECK(wire::f_request_seed() == med9::Bytes{0x27U, 0x01U});
    CHECK(wire::f_send_key(0xDEADBEEFU) == med9::Bytes{0x27U, 0x02U, 0xDEU, 0xADU, 0xBEU, 0xEFU});
    CHECK(wire::f_start_programming() == med9::Bytes{0x10U, 0x85U});
    CHECK(wire::f_routine_results(0xC4U) == med9::Bytes{0x33U, 0xC4U});
    CHECK(wire::f_transfer_exit() == med9::Bytes{0x37U});

    // Known encoder vector (note live flash always uses CAL_START..CAL_END-1).
    const auto erase = wire::f_erase(0x1C0000U, 0x1FFFFFU);
    REQUIRE(erase.ok());
    CHECK(to_hex(erase.value()) == "31c41c00001fffff01dc5a1000bf");

    const auto req_dl = wire::f_request_download(0x1C0000U, 0x030000U);
    REQUIRE(req_dl.ok());
    CHECK(to_hex(req_dl.value()) == "341c000011030000");

    const auto cksum = wire::f_checksum(0x1C0000U, 0x1EFFFFU, 0xA7C6U);
    REQUIRE(cksum.ok());
    CHECK(to_hex(cksum.value()) == "31c51c00001effffa7c6");

    // >24-bit addresses are rejected cleanly instead of silently truncating.
    CHECK(!wire::f_erase(0x01000000U, 0x1EFFFFU).ok());
    CHECK(!wire::f_request_download(0x1C0000U, 0x01000000U).ok());
    CHECK(!wire::f_checksum(0x1C0000U, 0x01000000U, 0x0000U).ok());
}

TEST_CASE("CodeRobert key and hand-computed 4-byte golden vector match") {
    namespace cr = med9::flash::coderobert;

    const std::string key_str(cr::kKey.begin(), cr::kKey.end());
    CHECK(key_str == "CodeRobert");

    // Hand-computed vector: 4 bytes of 0xAA.
    // Pre-XOR: 1a 01 | 00 04 | aa aa aa aa | c0 | 00 00 02 a8
    // XOR from offset 2 with "CodeRobert".
    const std::array<std::uint8_t, 4> input = {0xAAU, 0xAAU, 0xAAU, 0xAAU};
    const med9::Bytes got = cr::build_region_buffer(input);
    const med9::Bytes expected = {
        0x1AU, 0x01U, 0x43U, 0x6BU, 0xCEU, 0xCFU, 0xF8U,
        0xC5U, 0xA2U, 0x65U, 0x72U, 0x76U, 0xEBU,
    };
    CHECK(got == expected);
}

TEST_CASE("region_sum wraps mod 2^32") {
    namespace cr = med9::flash::coderobert;

    const std::array<std::uint8_t, 4> four_aa = {0xAAU, 0xAAU, 0xAAU, 0xAAU};
    CHECK(cr::region_sum(four_aa) == 0x2A8U);

    const med9::Bytes small_ff(0x101U, 0xFFU);
    CHECK(cr::region_sum(small_ff) == 0xFFU * 0x101U);

    // Genuine wrap past UINT32_MAX: 0x01010102 * 0xFF = 0x1000000FE -> 0xFE mod 2^32.
    const med9::Bytes wrapping_ff(0x01010102U, 0xFFU);
    CHECK(cr::region_sum(wrapping_ff) == 0xFEU);
}

TEST_CASE("transfer_data_frames splits into 240-byte chunks and matches 192 KB cal pin counts") {
    namespace cr = med9::flash::coderobert;

    med9::Bytes buf;
    buf.reserve(250U);
    for (std::size_t i = 0U; i < 250U; ++i) {
        buf.push_back(static_cast<std::uint8_t>(i));
    }

    const auto frames = cr::transfer_data_frames(buf);
    REQUIRE(frames.size() == 2U);
    CHECK(frames.at(0).size() == 242U);
    CHECK(frames.at(0).at(0) == 0xF1U);
    CHECK(frames.at(0).at(1) == 0x36U);
    CHECK(med9::Bytes(frames.at(0).begin() + 2, frames.at(0).end()) == med9::Bytes(buf.begin(), buf.begin() + 240));

    CHECK(frames.at(1).size() == 12U);
    CHECK(frames.at(1).at(0) == 0x0BU);
    CHECK(frames.at(1).at(1) == 0x36U);
    CHECK(med9::Bytes(frames.at(1).begin() + 2, frames.at(1).end()) == med9::Bytes(buf.begin() + 240, buf.end()));

    // 192 KiB (0x30000) cal region must produce exact 196,641 payload bytes and 820 TransferData frames.
    const med9::Bytes cal_192k(0x30000U, 0x5AU);
    const med9::Bytes encoded_cal = cr::build_region_buffer(cal_192k);
    CHECK(encoded_cal.size() == 196641U);
    const auto cal_frames = cr::transfer_data_frames(encoded_cal);
    CHECK(cal_frames.size() == 820U);
}

TEST_CASE("CodeRobert 0x3FFF chunk boundary, exact multiple, and round-trip") {
    namespace cr = med9::flash::coderobert;

    // Region just over one full chunk -> [3F FF] + 16383 bytes, then [00 05] + 5 bytes.
    const med9::Bytes over_one(cr::kChunk + 5U, 0x00U);
    med9::Bytes plain = cr::build_region_buffer(over_one);
    for (std::size_t off = 2U; off < plain.size(); ++off) {
        plain.at(off) ^= cr::kKey.at((off - 2U) % cr::kKey.size());
    }
    CHECK(plain.at(0) == 0x1AU);
    CHECK(plain.at(1) == 0x01U);
    CHECK(plain.at(2) == 0x3FU);
    CHECK(plain.at(3) == 0xFFU);
    const std::size_t fc = 4U + cr::kChunk;
    CHECK(plain.at(fc) == 0x00U);
    CHECK(plain.at(fc + 1U) == 0x05U);

    // Exact multiple of 0x3FFF still emits trailing [00 00] header.
    const med9::Bytes exact_one(cr::kChunk, 0x22U);
    med9::Bytes exact_plain = cr::build_region_buffer(exact_one);
    for (std::size_t off = 2U; off < exact_plain.size(); ++off) {
        exact_plain.at(off) ^= cr::kKey.at((off - 2U) % cr::kKey.size());
    }
    CHECK(exact_plain.at(fc) == 0x00U);
    CHECK(exact_plain.at(fc + 1U) == 0x00U);
    CHECK(exact_plain.at(fc + 2U) == 0xC0U);
    CHECK(cr::unwrap_payload(cr::build_region_buffer(exact_one)) == exact_one);

    // Multi-chunk PRNG round-trip (0x3FFF * 2 + 137 bytes).
    med9::Bytes sample;
    sample.reserve(cr::kChunk * 2U + 137U);
    std::uint32_t s = 0x12345678U;
    for (std::size_t i = 0U; i < cr::kChunk * 2U + 137U; ++i) {
        s = s * 1103515245U + 12345U;
        sample.push_back(static_cast<std::uint8_t>((s >> 16U) & 0xFFU));
    }
    const med9::Bytes encoded = cr::build_region_buffer(sample);
    CHECK(cr::unwrap_payload(encoded) == sample);

    // Hardened unwrap_payload rejects bad headers / truncated buffers without OOB.
    CHECK(cr::unwrap_payload(med9::Bytes{}).empty());
    CHECK(cr::unwrap_payload(med9::Bytes{0x1AU}).empty());
    CHECK(cr::unwrap_payload(med9::Bytes{0x00U, 0x01U, 0x00U, 0x05U}).empty());
    const med9::Bytes truncated{0x1AU, 0x01U, 0x43U, 0x6BU}; // declares 4 bytes, provides 0
    CHECK(cr::unwrap_payload(truncated).empty());
}
