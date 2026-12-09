#include "catalog.hpp"
#include "measuring.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

using namespace med9::diag;

namespace {

double val(std::uint8_t t, std::uint8_t a, std::uint8_t b) {
    return decode_field(t, a, b).value;
}

} // namespace

TEST_CASE("Measuring request frame is 21 <group>") {
    const auto req = measuring_request(0x01U);
    CHECK(req == std::array<std::uint8_t, 2>{0x21U, 0x01U});
    CHECK(measuring_request(0x73U) == std::array<std::uint8_t, 2>{0x21U, 0x73U});
}

TEST_CASE("Measuring test vectors match expected formulas") {
    CHECK(std::fabs(val(0x01U, 10U, 20U) - 40.0) < 1e-9);
    CHECK(std::fabs(val(0x05U, 50U, 200U) - 500.0) < 1e-9);
    CHECK(std::fabs(val(0x14U, 10U, 20U) - (-8.4375)) < 1e-9);
    CHECK(std::fabs(val(0x1aU, 2U, 100U) - 98.0) < 1e-9);
    CHECK(std::fabs(val(0x24U, 10U, 20U) - 25800.0) < 1e-9);
    // Default-display fabs for 0x04 and 0x1b:
    CHECK(std::fabs(val(0x04U, 50U, 200U) - 36.5) < 1e-9);
    CHECK(std::fabs(val(0x1bU, 100U, 100U) - 28.0) < 1e-9);
}

TEST_CASE("Real MED9.1 capture vectors (1K8907115F idle)") {
    // Engine Speed (0x01): G14.F0 0xc8,0x13 -> 760 /min
    CHECK(std::fabs(val(0x01U, 0xc8U, 0x13U) - 760.0) < 1e-9);
    // Injection Timing (0x16): G02.F2 0xff,0x03 -> 0.765 ms
    CHECK(std::fabs(val(0x16U, 0xffU, 0x03U) - 0.765) < 1e-9);
    // Engine Load (0x21): G02.F1 0x85,0x13 -> 14.2857... %
    CHECK(std::fabs(val(0x21U, 0x85U, 0x13U) - ((19.0 / 133.0) * 100.0)) < 1e-9);

    CHECK(decode_field(0x16U, 0xffU, 0x03U).unit == "ms");
    CHECK(decode_field(0x19U, 0x3fU, 0x02U).unit == "g/s");
    CHECK(decode_field(0x21U, 0x85U, 0x13U).unit == "%");
}

TEST_CASE("parse_measuring_reply caps displayed fields at 4 even when wire carries 8 triples") {
    const std::array<std::uint8_t, 26> reply = {
        0x61U, 0x01U,
        0x01U, 0xc8U, 0x15U,
        0x05U, 0x0aU, 0xb7U,
        0x14U, 0x32U, 0x80U,
        0x10U, 0xffU, 0x37U,
        0x25U, 0x00U, 0x00U,
        0x25U, 0x00U, 0x00U,
        0x25U, 0x00U, 0x00U,
        0x25U, 0x00U, 0x00U,
    };
    const auto parsed = parse_measuring_reply(reply);
    REQUIRE(parsed.ok());
    CHECK(parsed.value().group == 1U);
    REQUIRE(parsed.value().fields.size() == 4U);
    CHECK(parsed.value().fields.at(0U).raw_type == 0x01U);
    CHECK(parsed.value().fields.at(3U).raw_type == 0x10U);
}

TEST_CASE("parse_measuring_reply splits fields, tolerates short replies, rejects non-0x61") {
    const std::array<std::uint8_t, 14> reply = {
        0x61U, 0x01U,
        0x01U, 0x7dU, 0x20U,
        0x05U, 0x3cU, 0x7eU,
        0x00U, 0x00U, 0x00U,
        0x02U, 0x64U, 0x64U,
    };
    const auto parsed = parse_measuring_reply(reply);
    REQUIRE(parsed.ok());
    CHECK(parsed.value().group == 0x01U);
    REQUIRE(parsed.value().fields.size() == 4U);
    CHECK(parsed.value().fields.at(0U).known);
    CHECK(std::fabs(parsed.value().fields.at(0U).value - 800.0) < 1e-9);
    CHECK(parsed.value().fields.at(0U).unit == "/min");
    CHECK(parsed.value().fields.at(2U).text == std::optional<std::string>{"---"});
    CHECK(parsed.value().fields.at(0U).raw_type == 0x01U);
    CHECK(parsed.value().fields.at(0U).a == 0x7dU);
    CHECK(parsed.value().fields.at(0U).b == 0x20U);

    const std::array<std::uint8_t, 8> short_reply = {
        0x61U, 0x05U, 0x01U, 0x10U, 0x10U, 0x05U, 0x3cU, 0x7eU,
    };
    const auto short_parsed = parse_measuring_reply(short_reply);
    REQUIRE(short_parsed.ok());
    CHECK(short_parsed.value().fields.size() == 2U);

    const std::array<std::uint8_t, 3> nrc_reply = {0x7fU, 0x21U, 0x31U};
    CHECK(!parse_measuring_reply(nrc_reply).ok());
    CHECK(!parse_measuring_reply({}).ok());
}

TEST_CASE("decimals_for matches display format table") {
    CHECK(decimals_for(0x01U) == 0U);
    CHECK(decimals_for(0x02U) == 1U);
    CHECK(decimals_for(0x16U) == 2U);
    CHECK(decimals_for(0x19U) == 2U);
    CHECK(decimals_for(0x15U) == 3U);
    CHECK(decimals_for(0x3bU) == 4U);
    CHECK(decimals_for(0x1aU) == 1U);
}

TEST_CASE("0x21 division by zero emits Div.by.Zero! sentinel instead of infinity") {
    const auto f = decode_field(0x21U, 0U, 0x64U);
    CHECK(f.text == std::optional<std::string>{"Div.by.Zero!"});
    CHECK(std::isnan(f.value));
    CHECK(std::fabs(val(0x21U, 50U, 100U) - 200.0) < 1e-9);
}

TEST_CASE("Signed, offset-binary, and masked-word types decode accurately") {
    // 0xa5 mA = (b*256 + a) - 32768
    CHECK(std::fabs(val(0xa5U, 0x00U, 0x80U) - 0.0) < 1e-9);
    CHECK(std::fabs(val(0xa5U, 1U, 1U) - (-32511.0)) < 1e-9);
    CHECK(std::fabs(val(0xa5U, 0xffU, 0xffU) - 32767.0) < 1e-9);

    // 0x4e /s = (i8)b * 1.819
    CHECK(std::fabs(val(0x4eU, 0U, 0xffU) - (-1.819)) < 1e-6);
    // 0x20 signed byte b
    CHECK(std::fabs(val(0x20U, 0U, 0xffU) - (-1.0)) < 1e-9);

    // Masked-word signed int16 (not IEEE half-float)
    CHECK(std::fabs(val(0x45U, 1U, 0U) - 83.328) < 1e-2);
    CHECK(std::fabs(val(0x45U, 200U, 50U) - (-317.04)) < 1e-1);
    CHECK(std::fabs(val(0x45U, 128U, 0U) - (-333.31)) < 1e-1);
    CHECK(std::fabs(val(0x46U, 128U, 0U) - (-196.61)) < 1e-1);
    CHECK(std::fabs(val(0x54U, 0U, 128U) - 12.454) < 1e-2);
    CHECK(std::fabs(val(0x54U, 128U, 0U) - (-24.909)) < 1e-2);
}

TEST_CASE("Piecewise percent 0xa4, pair 0x2c, 0xa6 sign bit, and NTC 0x48") {
    CHECK(std::fabs(val(0xa4U, 0U, 80U) - 80.0) < 1e-9);
    CHECK(std::fabs(val(0xa4U, 0U, 150U) - 50.0) < 1e-9);
    CHECK(std::fabs(val(0xa4U, 0U, 220U) - 220.0) < 1e-9);
    CHECK(decode_field(0xa4U, 0U, 0xffU).text == std::optional<std::string>{"XXX"});

    CHECK(decode_field(0x2cU, 10U, 20U).text == std::optional<std::string>{"10:20"});

    CHECK(std::fabs(val(0xa6U, 2U, 0U) - 1280.0) < 1e-9);
    CHECK(std::fabs(val(0xa6U, 130U, 0U) - (-1280.0)) < 1e-9);

    const double expected_48 = ((211.0 - 255.0) * 255.0 + 255.0 * 255.0) / 4080.0;
    CHECK(std::fabs(val(0x48U, 255U, 255U) - expected_48) < 1e-9);
}

TEST_CASE("Text, enum, bitfield, ASCII, year, status 0x25, and raw placeholder types") {
    CHECK(decode_field(0x00U, 0U, 0U).text == std::optional<std::string>{"---"});
    CHECK(decode_field(0x0aU, 100U, 10U).text == std::optional<std::string>{"Cold"});
    CHECK(decode_field(0x0aU, 10U, 100U).text == std::optional<std::string>{"Warm"});
    CHECK(decode_field(0x1dU, 100U, 10U).text == std::optional<std::string>{"Map 1"});
    CHECK(decode_field(0x1dU, 10U, 100U).text == std::optional<std::string>{"Map 2"});
    CHECK(decode_field(0x10U, 0U, 0b10100101U).text == std::optional<std::string>{"10100101"});
    CHECK(decode_field(0x11U, static_cast<std::uint8_t>('O'), static_cast<std::uint8_t>('K')).text ==
          std::optional<std::string>{"OK"});
    CHECK(decode_field(0x7fU, 0U, 26U).text == std::optional<std::string>{"2026"});

    // Type 0x25 status-text without DB falls back to TXT %03u %03u (or " " when 0):
    CHECK(decode_field(0x25U, 0x00U, 0x67U).text == std::optional<std::string>{"TXT 000 103"});
    CHECK(decode_field(0x25U, 0xffU, 0xffU).text == std::optional<std::string>{"TXT 255 255"});
    CHECK(decode_field(0x25U, 0x00U, 0x00U).text == std::optional<std::string>{" "});
    CHECK(decode_field(0x7bU, 0x00U, 0x67U).text == std::optional<std::string>{""});

    // Placeholder / reserved / out-of-range ids render raw with known=false:
    const std::array<std::uint8_t, 9> raw_ids = {
        0x32U, 0x3dU, 0x6cU, 0x6dU, 0x6eU, 0x6fU, 0xa0U, 0xf0U, 200U,
    };
    for (const std::uint8_t t : raw_ids) {
        const auto f = decode_field(t, 0xabU, 0xcdU);
        CHECK(!f.known);
        CHECK(std::isnan(f.value));
        CHECK(f.raw_type == t);
        CHECK(f.a == 0xabU);
        CHECK(f.b == 0xcdU);
        REQUIRE(f.text.has_value());
    }
}

TEST_CASE("Default labels and units match freeze-frame resource table and spacing convention") {
    CHECK(default_label(0x74U) == "RPM");
    CHECK(default_unit(0x74U) == " /min");
    CHECK(default_label(0x02U) == "Load");
    CHECK(default_unit(0x02U) == " %");
    CHECK(default_label(0x07U) == "Speed");
    CHECK(default_unit(0x07U) == " km/h");
    CHECK(default_label(0x1aU) == "Temperature");
    CHECK(default_unit(0x1aU) == "°C"); // no leading space
    CHECK(default_label(0x12U) == "Absolute Pres.");
    CHECK(default_unit(0x12U) == " mbar");
    CHECK(default_label(0x15U) == "Voltage");
    CHECK(default_unit(0x15U) == " V");

    // Blank / out-of-range fallback:
    CHECK(default_label(0x00U) == "Value");
    CHECK(default_label(0xFFU) == "Value");
    CHECK(default_unit(0xFFU).empty());

    // display_unit fills in °C for temperature types (0x05 / 0x1a) while trimming leading spaces:
    CHECK(display_unit(decode_field(0x05U, 10U, 180U)) == "°C");
    CHECK(display_unit(decode_field(0x01U, 0xc8U, 0x13U)) == "/min");
    CHECK(display_unit(decode_field(0x2cU, 10U, 20U)).empty());
}

TEST_CASE("format_fixed and format_field_value resolve numeric precision and 0x25 status strings") {
    CHECK(format_fixed(760.0, 0U) == "760");
    CHECK(format_fixed(14.2857, 1U) == "14.3");
    CHECK(format_fixed(0.765, 2U) == "0.77");
    CHECK(format_fixed(-0.0, 1U) == "0.0");
    CHECK(format_fixed(-0.0001, 1U) == "0.0");

    // Outputs exceeding the 64-byte stack fast path fall back dynamically without returning empty:
    const std::string zeros63 = "0." + std::string(63U, '0');
    CHECK(format_fixed(0.0, 63U) == zeros63);
    CHECK(format_fixed(-1e-200, 63U) == zeros63);
    const std::string big64 = format_fixed(1e64, 0U);
    CHECK(big64.size() == 65U);
    CHECK(big64.front() == '1');
    CHECK(!format_fixed(std::numeric_limits<double>::max(), 255U).empty());

    const auto status_field = decode_field(0x25U, 0x00U, 0x67U); // 103 -> 90103 -> "Enabled"
    CHECK(format_field_value(status_field, nullptr) == "TXT 000 103");

    const auto catalog_res = DiagCatalog::load(std::filesystem::path{MED9_SOURCE_DIR "/data"});
    REQUIRE(catalog_res.ok());
    const DiagCatalog& cat = catalog_res.value();

    CHECK(format_field_value(status_field, &cat) == "Enabled");
    CHECK(format_field_value(decode_field(0x25U, 0x00U, 0x00U), &cat) == " ");
    CHECK(format_field_value(decode_field(0x25U, 0x27U, 0x0FU), &cat) == "TNF 039 015"); // 99999 absent
    CHECK(format_field_value(decode_field(0x25U, 0x27U, 0x11U), &cat) == "TNF 039 017"); // 10001 must not hit DTC 100001
    CHECK(format_field_value(decode_field(0x01U, 0xc8U, 0x13U), &cat) == "760");
}
