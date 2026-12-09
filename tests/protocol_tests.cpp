#include "protocol.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <ostream>
#include <string>
#include <string_view>
#include <vector>

namespace {

med9::Bytes to_bytes(std::string_view text) {
    med9::Bytes out;
    out.reserve(text.size());
    for (const char ch : text) {
        out.push_back(static_cast<std::uint8_t>(ch));
    }
    return out;
}

} // namespace

TEST_CASE("Checked big-endian read/write and append helpers") {
    med9::Bytes buf;
    med9::proto::append_be16(buf, 0x1234U);
    REQUIRE(med9::proto::append_be24(buf, 0x1C0000U).ok());
    med9::proto::append_be32(buf, 0xDEADBEEFU);

    CHECK(buf == med9::Bytes{0x12U, 0x34U, 0x1CU, 0x00U, 0x00U, 0xDEU, 0xADU, 0xBEU, 0xEFU});

    const auto u8 = med9::proto::read_u8(buf, 2U);
    REQUIRE(u8.ok());
    CHECK(u8.value() == 0x1CU);

    const auto u16 = med9::proto::read_be16(buf, 0U);
    REQUIRE(u16.ok());
    CHECK(u16.value() == 0x1234U);

    const auto u32 = med9::proto::read_be32(buf, 5U);
    REQUIRE(u32.ok());
    CHECK(u32.value() == 0xDEADBEEFU);

    // Out-of-range reads and >24-bit writes fail cleanly with InvalidInput.
    CHECK(!med9::proto::read_u8(buf, buf.size()).ok());
    CHECK(!med9::proto::read_be16(buf, buf.size() - 1U).ok());
    CHECK(!med9::proto::read_be32(buf, buf.size() - 3U).ok());
    CHECK(!med9::proto::write_be32(buf, buf.size() - 3U, 0U).ok());

    const auto overflow24 = med9::proto::append_be24(buf, 0x01000000U);
    REQUIRE(!overflow24.ok());
    CHECK(overflow24.error().kind == med9::ErrorKind::InvalidInput);
}

TEST_CASE("CRC-32 matches standard zlib vector and region_checksum16 extracts low 16 bits") {
    const med9::Bytes vec = to_bytes("123456789");
    CHECK(med9::proto::crc32(vec) == 0xCBF43926U);
    CHECK(med9::proto::region_checksum16(vec) == 0x3926U);
    CHECK(med9::proto::crc32(std::span<const std::uint8_t>{}) == 0x00000000U);
}

TEST_CASE("Read-only KWP2000 builders and Fast Timing (0x83) match capture vectors") {
    CHECK(med9::proto::f_read_id(0x9BU) == med9::Bytes{0x1AU, 0x9BU});
    CHECK(med9::proto::f_stop_session() == med9::Bytes{0x20U});
    CHECK(med9::proto::f_stop_communication() == med9::Bytes{0x82U});

    // Confirmed byte-exact against decrypted MED9.1 capture:
    // OUT 83 00 -> IN C3 00 00 ff 00 ff 00 -> OUT 83 03 00 ff 00 ff 00 -> IN C3 03.
    CHECK(med9::proto::f_access_timing_read_limits() == med9::Bytes{0x83U, 0x00U});
    const std::array<std::uint8_t, 5> limits = {0x00U, 0xFFU, 0x00U, 0xFFU, 0x00U};
    CHECK(med9::proto::f_access_timing_set(limits) ==
          med9::Bytes{0x83U, 0x03U, 0x00U, 0xFFU, 0x00U, 0xFFU, 0x00U});
}

TEST_CASE("strip_kwp_header unframes 80 LL responsePending only") {
    const med9::Bytes framed{0x80U, 0x03U, 0x7FU, 0x10U, 0x78U};
    CHECK(med9::proto::strip_kwp_header(framed) == med9::Bytes{0x7FU, 0x10U, 0x78U});

    const med9::Bytes pos1{0x50U, 0x85U, 0x01U};
    CHECK(med9::proto::strip_kwp_header(pos1) == pos1);

    const med9::Bytes pos2{0x67U, 0x02U, 0x34U};
    CHECK(med9::proto::strip_kwp_header(pos2) == pos2);

    const med9::Bytes pos3{0x5AU, 0x9CU, 0x00U, 0x28U, 0x04U, 0x00U};
    CHECK(med9::proto::strip_kwp_header(pos3) == pos3);

    // Length mismatch must stay untouched.
    const med9::Bytes mismatch{0x80U, 0x09U, 0x7FU, 0x10U, 0x78U};
    CHECK(med9::proto::strip_kwp_header(mismatch) == mismatch);

    // Zero-length 80 00 must stay untouched (never turn into empty dropped-link reply).
    const med9::Bytes zero_len{0x80U, 0x00U};
    CHECK(med9::proto::strip_kwp_header(zero_len) == zero_len);

    // Empty stays empty.
    CHECK(med9::proto::strip_kwp_header(med9::Bytes{}).empty());
}

TEST_CASE("VW part-number and ASCII ident scanners match MED9.1 fixtures") {
    constexpr char kCalIdent[] =
        "CDLF\0" "1K8907115F  \0" "2.0l R4/4V TFSI     \0" "0030\0" "0261S02782\0" "1037507221\0" "A5.3.6\0";
    const std::string_view cal_ident(kCalIdent, sizeof(kCalIdent) - 1U);
    const med9::Bytes ident_bytes = to_bytes(cal_ident);

    CHECK(med9::proto::vw_part_numbers(ident_bytes) == std::vector<std::string>{"1K8907115F"});

    const auto ids = med9::proto::ascii_ids(ident_bytes);
    CHECK(ids.size() >= 3U);

    // Contiguous OS-region copy with no left delimiter.
    CHECK(med9::proto::vw_part_numbers(to_bytes("D915E_6A6110375072211K8907115F  ")) ==
          std::vector<std::string>{"1K8907115F"});

    // Distinct PNs are deduped in first-seen order.
    constexpr char kMulti[] = "\0" "1K8907115F\0...1K8907115F...8P0907115B \0";
    const std::string_view multi(kMulti, sizeof(kMulti) - 1U);
    CHECK(med9::proto::vw_part_numbers(to_bytes(multi)) ==
          std::vector<std::string>{"1K8907115F", "8P0907115B"});

    // Letter in third position (06F907115A, 06J907115).
    CHECK(med9::proto::vw_part_numbers(to_bytes(" 06F907115A ")) == std::vector<std::string>{"06F907115A"});
    CHECK(med9::proto::vw_part_numbers(to_bytes("06J907115 ")) == std::vector<std::string>{"06J907115"});

    // Rejects longer numeric runs, wrong main group, and binary noise.
    CHECK(med9::proto::vw_part_numbers(to_bytes("X1K89071159X")).empty());
    CHECK(med9::proto::vw_part_numbers(to_bytes("1K0906115J")).empty());
    CHECK(med9::proto::vw_part_numbers(med9::Bytes{0U, 1U, 2U, 0x39U, 0x30U, 0x37U, 0xFFU, 0x00U}).empty());

    // Base strips revision letter.
    CHECK(med9::proto::vw_pn_base("1K8907115F") == "1K8907115");
    CHECK(med9::proto::vw_pn_base("1K8907115G") == "1K8907115");
    CHECK(med9::proto::vw_pn_base("1K8907115F") != med9::proto::vw_pn_base("8P0907115B"));
}
