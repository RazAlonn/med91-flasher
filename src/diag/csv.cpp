#include "csv.hpp"

#include <utility>

namespace med9::diag {

namespace {

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const std::u8string u8 = path.u8string();
    std::string out;
    out.reserve(u8.size());
    for (const char8_t ch : u8) {
        out.push_back(static_cast<char>(ch));
    }
    return out;
}

} // namespace

std::string csv_escape(std::string_view cell) {
    const bool needs_quotes = cell.find_first_of(",\"\r\n") != std::string_view::npos;
    if (!needs_quotes) {
        return std::string{cell};
    }
    std::string out;
    out.reserve(cell.size() + 4U);
    out.push_back('"');
    for (const char ch : cell) {
        if (ch == '"') {
            out.push_back('"');
        }
        out.push_back(ch);
    }
    out.push_back('"');
    return out;
}

std::string format_csv_column_header(const CsvColumn& col) {
    std::string header = col.name.empty() ? std::string{"Value"} : col.name;
    if (!col.unit.empty()) {
        header.append(" (");
        header.append(col.unit);
        header.push_back(')');
    }
    return header;
}

std::string format_csv_header(std::span<const CsvColumn> columns) {
    std::string line = "Time (s)";
    for (const CsvColumn& col : columns) {
        line.push_back(',');
        line.append(csv_escape(format_csv_column_header(col)));
    }
    line.append("\r\n");
    return line;
}

std::string format_csv_row(double elapsed_sec, std::span<const std::string> values) {
    std::string line = format_fixed(elapsed_sec, 3U);
    for (const std::string& cell : values) {
        line.push_back(',');
        line.append(csv_escape(cell));
    }
    line.append("\r\n");
    return line;
}

std::vector<CsvColumn> build_csv_columns(
    std::span<const MeasuringGroup> sample,
    const DiagCatalog* catalog,
    std::optional<EngineFamily> family) {
    std::vector<CsvColumn> cols;
    for (const MeasuringGroup& grp : sample) {
        for (std::size_t idx = 0U; idx < grp.fields.size(); ++idx) {
            const auto field_num = static_cast<std::uint8_t>(idx + 1U);
            const MeasuringField& field = grp.fields.at(idx);

            CsvColumn col;
            col.group = grp.group;
            col.field = field_num;

            if (catalog != nullptr && family.has_value()) {
                if (const auto label = catalog->measuring_label(*family, grp.group, field_num);
                    label.has_value()) {
                    col.name = label->name;
                    col.unit = label->unit;
                }
            }
            if (col.name.empty()) {
                col.name = std::string{default_label(field.raw_type)};
            }
            if (col.unit.empty()) {
                col.unit = std::string{display_unit(field)};
            }
            cols.push_back(std::move(col));
        }
    }
    return cols;
}

std::vector<CsvColumn> resolve_csv_columns(
    std::span<const CsvColumn> requested,
    std::span<const MeasuringGroup> sample) {
    std::vector<CsvColumn> cols;
    cols.reserve(requested.size());
    for (const CsvColumn& req : requested) {
        CsvColumn col = req;
        if (col.field >= 1U) {
            const std::size_t field_idx = static_cast<std::size_t>(col.field) - 1U;
            for (const MeasuringGroup& grp : sample) {
                if (grp.group == col.group && field_idx < grp.fields.size()) {
                    const MeasuringField& field = grp.fields.at(field_idx);
                    if (col.name.empty()) {
                        col.name = std::string{default_label(field.raw_type)};
                    }
                    if (col.unit.empty()) {
                        col.unit = std::string{display_unit(field)};
                    }
                    break;
                }
            }
        }
        cols.push_back(std::move(col));
    }
    return cols;
}

std::vector<std::string> format_csv_values(
    std::span<const CsvColumn> columns,
    std::span<const MeasuringGroup> sample,
    const DiagCatalog* catalog) {
    std::vector<std::string> values;
    values.reserve(columns.size());

    for (const CsvColumn& col : columns) {
        std::string cell;
        if (col.field >= 1U) {
            const std::size_t field_idx = static_cast<std::size_t>(col.field) - 1U;
            for (const MeasuringGroup& grp : sample) {
                if (grp.group == col.group) {
                    if (field_idx < grp.fields.size()) {
                        cell = format_field_value(grp.fields.at(field_idx), catalog);
                    }
                    break;
                }
            }
        }
        values.push_back(std::move(cell));
    }

    return values;
}

Result<DiagnosticCsvWriter> DiagnosticCsvWriter::open(
    const std::filesystem::path& path,
    std::span<const CsvColumn> columns) {
    if (columns.empty()) {
        return Error::invalid_input("Cannot open diagnostic CSV with zero columns");
    }
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!stream) {
        return Error::io("Unable to create diagnostic CSV file: " + path_to_utf8(path));
    }
    const std::string header = format_csv_header(columns);
    stream.write(header.data(), static_cast<std::streamsize>(header.size()));
    stream.flush();
    if (!stream.good()) {
        return Error::io("Failed writing header to diagnostic CSV file: " + path_to_utf8(path));
    }
    std::vector<CsvColumn> cols(columns.begin(), columns.end());
    return DiagnosticCsvWriter(std::move(stream), std::move(cols));
}

Done DiagnosticCsvWriter::write_row(double elapsed_sec, std::span<const std::string> values) {
    if (values.size() != columns_.size()) {
        return Error::invalid_input(
            "CSV row column count mismatch: expected " + std::to_string(columns_.size()) +
            ", got " + std::to_string(values.size()));
    }
    const std::string row = format_csv_row(elapsed_sec, values);
    stream_.write(row.data(), static_cast<std::streamsize>(row.size()));
    if (!stream_.good()) {
        return Error::io("Failed writing row to diagnostic CSV file");
    }
    ++rows_written_;
    return ok();
}

Done DiagnosticCsvWriter::write_sample(
    double elapsed_sec,
    std::span<const MeasuringGroup> sample,
    const DiagCatalog* catalog) {
    const auto values = format_csv_values(columns_, sample, catalog);
    return write_row(elapsed_sec, values);
}

Done DiagnosticCsvWriter::flush() {
    stream_.flush();
    if (!stream_.good()) {
        return Error::io("Failed flushing diagnostic CSV file");
    }
    return ok();
}

} // namespace med9::diag
