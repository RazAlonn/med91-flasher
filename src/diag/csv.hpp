#pragma once

#include "catalog.hpp"
#include "measuring.hpp"
#include "result.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace med9::diag {

struct CsvColumn {
    std::uint8_t group = 0U;
    std::uint8_t field = 0U; // 1..4 (displayed F0..F3)
    std::string name;
    std::string unit;

    [[nodiscard]] friend bool operator==(const CsvColumn&, const CsvColumn&) = default;
};

// RFC-4180 cell escaping (wraps in quotes and doubles embedded quotes when needed).
[[nodiscard]] std::string csv_escape(std::string_view cell);

// Plain-English column header by measurement name (and unit when present):
// e.g. "Engine Speed (G28) (/min)" or "Basic Setting Requirements".
[[nodiscard]] std::string format_csv_column_header(const CsvColumn& col);

// Format the CSV header row ("Time (s),...") terminated with CRLF.
[[nodiscard]] std::string format_csv_header(std::span<const CsvColumn> columns);

// Format one CSV sample row (elapsed seconds to 3 decimals + escaped cell values) with CRLF.
[[nodiscard]] std::string format_csv_row(
    double elapsed_sec,
    std::span<const std::string> values);

// Build CSV column definitions from a measuring sample, resolving names from `catalog` if present
// and falling back to default type labels/units.
[[nodiscard]] std::vector<CsvColumn> build_csv_columns(
    std::span<const MeasuringGroup> sample,
    const DiagCatalog* catalog = nullptr,
    std::optional<EngineFamily> family = std::nullopt);

// Resolve units from `sample` for an explicit list of watched columns (preserving order).
[[nodiscard]] std::vector<CsvColumn> resolve_csv_columns(
    std::span<const CsvColumn> requested,
    std::span<const MeasuringGroup> sample);

// Extract formatted cell values aligned to `columns` for one measuring sample.
// Missing groups or fields produce empty cells.
[[nodiscard]] std::vector<std::string> format_csv_values(
    std::span<const CsvColumn> columns,
    std::span<const MeasuringGroup> sample,
    const DiagCatalog* catalog = nullptr);

// Streaming UTF-8 Diagnostic CSV file writer (move-only, RAII close, Result-based error handling).
class DiagnosticCsvWriter {
public:
    DiagnosticCsvWriter(const DiagnosticCsvWriter&) = delete;
    DiagnosticCsvWriter& operator=(const DiagnosticCsvWriter&) = delete;
    DiagnosticCsvWriter(DiagnosticCsvWriter&&) noexcept = default;
    DiagnosticCsvWriter& operator=(DiagnosticCsvWriter&&) noexcept = default;
    ~DiagnosticCsvWriter() = default;

    [[nodiscard]] static Result<DiagnosticCsvWriter> open(
        const std::filesystem::path& path,
        std::span<const CsvColumn> columns);

    [[nodiscard]] Done write_row(double elapsed_sec, std::span<const std::string> values);
    [[nodiscard]] Done write_sample(
        double elapsed_sec,
        std::span<const MeasuringGroup> sample,
        const DiagCatalog* catalog = nullptr);
    [[nodiscard]] Done flush();

    [[nodiscard]] std::size_t rows_written() const noexcept { return rows_written_; }
    [[nodiscard]] const std::vector<CsvColumn>& columns() const noexcept { return columns_; }

private:
    DiagnosticCsvWriter(std::ofstream stream, std::vector<CsvColumn> columns) noexcept
        : stream_(std::move(stream)),
          columns_(std::move(columns)) {}

    std::ofstream stream_;
    std::vector<CsvColumn> columns_;
    std::size_t rows_written_ = 0U;
};

} // namespace med9::diag
