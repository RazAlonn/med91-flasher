#include "catalog.hpp"
#include "csv.hpp"

#include <doctest/doctest.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace med9::diag;

namespace {

std::string read_all(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

} // namespace

TEST_CASE("csv_escape follows RFC-4180 quoting rules") {
    CHECK(csv_escape("760") == "760");
    CHECK(csv_escape("-8.4") == "-8.4");
    CHECK(csv_escape("a,b") == "\"a,b\"");
    CHECK(csv_escape("say \"ok\"") == "\"say \"\"ok\"\"\"");
    CHECK(csv_escape("line1\nline2") == "\"line1\nline2\"");
}

TEST_CASE("Diagnostic CSV builds catalog-backed columns, formats samples, and writes clean CRLF output") {
    const auto cat_res = DiagCatalog::load(std::filesystem::path{MED9_SOURCE_DIR "/data"});
    REQUIRE(cat_res.ok());
    const DiagCatalog& cat = cat_res.value();

    // Sample 1: Group 1 (RPM, Coolant Temp, Lambda %, Bitfield) + Group 2 (status 0x25 = Enabled)
    MeasuringGroup g1;
    g1.group = 1U;
    g1.fields = {
        decode_field(0x01U, 0xc8U, 0x13U), // 760 /min
        decode_field(0x05U, 0x0aU, 0xb7U), // (183-100)*10*0.1 = 83.0 °C
        decode_field(0x14U, 0x32U, 0x80U), // 0.0 %
        decode_field(0x10U, 0xffU, 0x37U), // 00110111
    };

    MeasuringGroup g2;
    g2.group = 2U;
    g2.fields = {
        decode_field(0x25U, 0x00U, 0x67U), // Enabled
    };

    const std::vector<MeasuringGroup> sample1 = {g1, g2};
    const auto cols = build_csv_columns(sample1, &cat, EngineFamily::Cdl);
    REQUIRE(cols.size() == 5U);
    CHECK(cols.at(0U).name == "Engine Speed (G28)");
    CHECK(cols.at(0U).unit == "/min");
    CHECK(cols.at(1U).name == "Coolant Temperature (G62)");
    CHECK(cols.at(1U).unit == "°C");
    CHECK(cols.at(4U).group == 2U);
    CHECK(cols.at(4U).field == 1U);

    const std::string header = format_csv_header(cols);
    CHECK(header.find("Time (s),Engine Speed (G28) (/min),Coolant Temperature (G62) (°C)") == 0U);
    CHECK(header.ends_with("\r\n"));

    // Resolve units for an explicit subset of watched measurements (only 2 of the 5 fields):
    const std::vector<CsvColumn> watched_req = {
        {1U, 1U, "Engine Speed (G28)", ""},
        {2U, 1U, "Misfire Recognition", ""},
    };
    const auto watched_cols = resolve_csv_columns(watched_req, sample1);
    REQUIRE(watched_cols.size() == 2U);
    CHECK(watched_cols.at(0U).unit == "/min");
    CHECK(format_csv_header(watched_cols) == "Time (s),Engine Speed (G28) (/min),Misfire Recognition\r\n");
    const auto watched_vals = format_csv_values(watched_cols, sample1, &cat);
    REQUIRE(watched_vals.size() == 2U);
    CHECK(watched_vals.at(0U) == "760");
    CHECK(watched_vals.at(1U) == "Enabled");

    // Write 2 rows (second sample missing group 2 -> blank cell):
    const auto csv_path = std::filesystem::temp_directory_path() / "med9_diag_csv_test.csv";
    std::error_code ec;
    std::filesystem::remove(csv_path, ec);

    {
        auto writer_res = DiagnosticCsvWriter::open(csv_path, cols);
        REQUIRE(writer_res.ok());
        auto writer = std::move(writer_res).value();

        REQUIRE(writer.write_sample(0.0, sample1, &cat).ok());
        const std::vector<MeasuringGroup> sample2 = {g1}; // group 2 missed in this poll
        REQUIRE(writer.write_sample(0.048, sample2, &cat).ok());
        REQUIRE(writer.flush().ok());
        CHECK(writer.rows_written() == 2U);

        // Column count mismatch must fail with InvalidInput:
        const std::vector<std::string> wrong_width = {"only_one"};
        const auto bad = writer.write_row(0.1, wrong_width);
        REQUIRE(!bad.ok());
        CHECK(bad.error().kind == med9::ErrorKind::InvalidInput);
    }

    const std::string content = read_all(csv_path);
    std::filesystem::remove(csv_path, ec);

    const std::string expected_row1 = "0.000,760,83.0,0.0,00110111,Enabled\r\n";
    const std::string expected_row2 = "0.048,760,83.0,0.0,00110111,\r\n";
    CHECK(content == header + expected_row1 + expected_row2);
}

TEST_CASE("DiagnosticCsvWriter rejects empty column list") {
    const auto csv_path = std::filesystem::temp_directory_path() / "med9_diag_csv_empty.csv";
    const std::vector<CsvColumn> empty_cols;
    const auto res = DiagnosticCsvWriter::open(csv_path, empty_cols);
    REQUIRE(!res.ok());
    CHECK(res.error().kind == med9::ErrorKind::InvalidInput);
}

TEST_CASE("DiagnosticCsvWriter::open returns ErrorKind::Io without throwing on non-ANSI Unicode paths") {
    const std::filesystem::path missing_unicode_dir =
        std::filesystem::temp_directory_path() /
        std::filesystem::path(std::u8string{u8"med9_missing_\u65E5\u672C\u8A9E_\u05E9\u05DC\u05D5\u05DD"});
    const auto csv_path = missing_unicode_dir / "out.csv";
    const std::vector<CsvColumn> cols = {{1U, 1U, "Engine Speed", "/min"}};

    const auto res = DiagnosticCsvWriter::open(csv_path, cols);
    REQUIRE(!res.ok());
    CHECK(res.error().kind == med9::ErrorKind::Io);
    CHECK(res.error().message.find("out.csv") != std::string::npos);
}
