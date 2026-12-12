#include "private/engine_mapping.hpp"

#include "capture.hpp"
#include "protocol.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <fstream>
#include <system_error>
#include <type_traits>
#include <utility>

namespace med9::engine_private {

namespace {

constexpr std::size_t kExpectedBinSize = 0x200000U;

[[nodiscard]] bool ascii_contains_ci(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty() || needle.size() > haystack.size()) {
        return false;
    }
    const auto to_lower = [](char c) noexcept -> char {
        if (c >= 'A' && c <= 'Z') {
            return static_cast<char>(c - 'A' + 'a');
        }
        return c;
    };
    for (std::size_t i = 0U; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0U; j < needle.size(); ++j) {
            if (to_lower(haystack.at(i + j)) != to_lower(needle.at(j))) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::string format_hex_bytes(std::span<const std::uint8_t> data) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    if (!data.empty()) {
        out.reserve(data.size() * 3U - 1U);
    }
    bool first = true;
    for (const std::uint8_t b : data) {
        if (!first) {
            out.push_back(' ');
        }
        first = false;
        out.push_back(kHex[(b >> 4U) & 0x0FU]);
        out.push_back(kHex[b & 0x0FU]);
    }
    return out;
}

[[nodiscard]] std::string printable_ascii(
    std::span<const std::uint8_t> bytes,
    std::size_t start,
    std::size_t count) {
    std::string out;
    if (start >= bytes.size() || count == 0U) {
        return out;
    }
    const std::size_t len = std::min(bytes.size() - start, count);
    out.reserve(len);
    for (const std::uint8_t b : bytes.subspan(start, len)) {
        out.push_back((b >= 0x20U && b < 0x7FU) ? static_cast<char>(b) : ' ');
    }
    return out;
}

[[nodiscard]] std::string collapse_spaces(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    bool in_space = true;
    for (const char ch : text) {
        const bool is_ws = (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n');
        if (is_ws) {
            if (!in_space) {
                out.push_back(' ');
                in_space = true;
            }
        } else {
            out.push_back(ch);
            in_space = false;
        }
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

[[nodiscard]] std::vector<std::string> split_spaces(std::string_view text) {
    std::vector<std::string> tokens;
    std::size_t i = 0U;
    while (i < text.size()) {
        while (i < text.size() && text.at(i) == ' ') {
            ++i;
        }
        const std::size_t start = i;
        while (i < text.size() && text.at(i) != ' ') {
            ++i;
        }
        if (i > start) {
            tokens.emplace_back(text.substr(start, i - start));
        }
    }
    return tokens;
}

[[nodiscard]] std::string format_vag_number(std::string_view pn) {
    if (pn.size() < 9U) {
        return std::string(pn);
    }
    std::string out;
    out.reserve(pn.size() + 3U);
    out.append(pn.substr(0U, 3U));
    out.push_back(' ');
    out.append(pn.substr(3U, 3U));
    out.push_back(' ');
    out.append(pn.substr(6U, 3U));
    if (pn.size() > 9U) {
        out.push_back(' ');
        out.append(pn.substr(9U));
    }
    return out;
}

[[nodiscard]] bool is_valid_utf8(std::string_view text) noexcept {
    std::size_t i = 0U;
    while (i < text.size()) {
        const auto b0 = static_cast<unsigned char>(text.at(i));
        if (b0 == 0x00U) {
            return false;
        }
        if (b0 <= 0x7FU) {
            ++i;
            continue;
        }
        if (b0 >= 0xC2U && b0 <= 0xDFU) {
            if (i + 1U >= text.size()) {
                return false;
            }
            const auto b1 = static_cast<unsigned char>(text.at(i + 1U));
            if (b1 < 0x80U || b1 > 0xBFU) {
                return false;
            }
            i += 2U;
            continue;
        }
        if (b0 >= 0xE0U && b0 <= 0xEFU) {
            if (i + 2U >= text.size()) {
                return false;
            }
            const auto b1 = static_cast<unsigned char>(text.at(i + 1U));
            const auto b2 = static_cast<unsigned char>(text.at(i + 2U));
            if (b2 < 0x80U || b2 > 0xBFU) {
                return false;
            }
            if (b0 == 0xE0U) {
                if (b1 < 0xA0U || b1 > 0xBFU) {
                    return false;
                }
            } else if (b0 == 0xEDU) {
                // Reject UTF-16 surrogate code points (U+D800..U+DFFF).
                if (b1 < 0x80U || b1 > 0x9FU) {
                    return false;
                }
            } else if (b1 < 0x80U || b1 > 0xBFU) {
                return false;
            }
            i += 3U;
            continue;
        }
        if (b0 >= 0xF0U && b0 <= 0xF4U) {
            if (i + 3U >= text.size()) {
                return false;
            }
            const auto b1 = static_cast<unsigned char>(text.at(i + 1U));
            const auto b2 = static_cast<unsigned char>(text.at(i + 2U));
            const auto b3 = static_cast<unsigned char>(text.at(i + 3U));
            if (b2 < 0x80U || b2 > 0xBFU || b3 < 0x80U || b3 > 0xBFU) {
                return false;
            }
            if (b0 == 0xF0U) {
                if (b1 < 0x90U || b1 > 0xBFU) {
                    return false;
                }
            } else if (b0 == 0xF4U) {
                // Reject code points above U+10FFFF.
                if (b1 < 0x80U || b1 > 0x8FU) {
                    return false;
                }
            } else if (b1 < 0x80U || b1 > 0xBFU) {
                return false;
            }
            i += 4U;
            continue;
        }
        return false;
    }
    return true;
}

[[nodiscard]] std::string longest_printable_run(std::span<const std::uint8_t> bytes, std::size_t start) {
    std::string best;
    std::string cur;
    if (start >= bytes.size()) {
        return best;
    }
    // Collapse whitespace before comparing lengths so blank space-padded fields
    // cannot outscore a shorter component descriptor.
    const auto consider = [&]() {
        std::string collapsed = collapse_spaces(cur);
        if (collapsed.size() > best.size()) {
            best = std::move(collapsed);
        }
        cur.clear();
    };
    for (const std::uint8_t b : bytes.subspan(start)) {
        if (b >= 0x20U && b < 0x7FU) {
            cur.push_back(static_cast<char>(b));
        } else {
            consider();
        }
    }
    consider();
    return best;
}

} // namespace

bool voltage_allows_write(const VoltageSnapshot& v) noexcept {
    switch (v.status) {
        case VoltageStatus::Millivolts:
            return v.millivolts > 0U;
        case VoltageStatus::Unavailable:
            return true;
        case VoltageStatus::ReadFailed:
            return false;
    }
    return false;
}

UiGates compute_gates(
    Activity activity,
    const VoltageSnapshot& voltage,
    bool abort_pending) noexcept {
    const bool idle = (activity == Activity::Idle);
    UiGates g;
    g.can_identify = idle;
    g.can_write = idle && voltage_allows_write(voltage);
    g.can_measure = idle;
    g.can_faults = idle;
    g.can_abort = (activity == Activity::Writing) && !abort_pending;
    g.can_change_cable = idle;
    return g;
}

CableState to_cable_state(LinkHealth health) noexcept {
    switch (health) {
        case LinkHealth::Searching:
            return CableState::Searching;
        case LinkHealth::Connected:
            return CableState::Connected;
        case LinkHealth::DriverBlocked:
            return CableState::DriverBlocked;
        case LinkHealth::PermissionDenied:
            return CableState::PermissionDenied;
        case LinkHealth::Busy:
            return CableState::Busy;
    }
    return CableState::Searching;
}

LinkSnapshot to_link_snapshot(const LinkStatus& status) {
    LinkSnapshot out;
    out.state = to_cable_state(status.health);
    out.active_id = status.active_id;
    out.active_label = status.active_label;
    out.guidance = status.guidance;
    out.auto_selected = status.auto_selected;
    out.preferred_id = status.preferred_id;
    out.choices.reserve(status.choices.size());
    for (const auto& c : status.choices) {
        out.choices.push_back(CableOption{c.id, c.label, c.ready});
    }
    return out;
}

VoltageSnapshot to_voltage_snapshot(const VoltageReading& reading) {
    VoltageSnapshot out;
    switch (reading.kind) {
        case VoltageKind::Millivolts:
            out.status = VoltageStatus::Millivolts;
            out.millivolts = reading.millivolts;
            out.detail = reading.detail;
            break;
        case VoltageKind::Unavailable:
            out.status = VoltageStatus::Unavailable;
            out.millivolts = 0U;
            out.detail = reading.detail;
            break;
        case VoltageKind::ReadFailed:
            out.status = VoltageStatus::ReadFailed;
            out.millivolts = 0U;
            out.detail = reading.detail;
            break;
    }
    return out;
}

Result<std::filesystem::path> path_from_utf8(std::string_view utf8) {
    if (!is_valid_utf8(utf8)) {
        return Error::invalid_input("File path is not valid UTF-8.");
    }
    try {
        std::u8string u8;
        u8.reserve(utf8.size());
        for (const char ch : utf8) {
            u8.push_back(static_cast<char8_t>(static_cast<unsigned char>(ch)));
        }
        return std::filesystem::path(u8);
    } catch (const std::exception&) {
        return Error::invalid_input("File path could not be converted from UTF-8.");
    }
}

std::string path_to_utf8(const std::filesystem::path& path) {
    try {
        const std::u8string u8 = path.u8string();
        std::string out;
        out.reserve(u8.size());
        for (const char8_t ch : u8) {
            out.push_back(static_cast<char>(ch));
        }
        return out;
    } catch (const std::exception&) {
        // Native Windows paths may contain unpaired UTF-16 surrogates; fall back to lossy ASCII
        // so error formatting never throws out of IO or worker paths.
        std::string fallback;
        const auto& native = path.native();
        fallback.reserve(native.size());
        for (const auto ch : native) {
            const auto code = static_cast<std::uint32_t>(
                static_cast<std::make_unsigned_t<std::filesystem::path::value_type>>(ch));
            fallback.push_back((code >= 0x20U && code < 0x7FU) ? static_cast<char>(code) : '?');
        }
        return fallback;
    }
}

LogLevel classify_log_level(std::string_view text) noexcept {
    if (ascii_contains_ci(text, "error") || ascii_contains_ci(text, "failed") ||
        ascii_contains_ci(text, "refused")) {
        return LogLevel::Error;
    }
    if (ascii_contains_ci(text, "warning") || ascii_contains_ci(text, "warn") ||
        ascii_contains_ci(text, "abort") || ascii_contains_ci(text, "unconfirmed")) {
        return LogLevel::Warning;
    }
    return LogLevel::Info;
}

void capture_frame_record(const flash::FrameRecord& rec) noexcept {
    try {
        std::string nrc = "-";
        if (rec.nrc.has_value()) {
            char buf[8] = {};
            const int n = std::snprintf(buf, sizeof(buf), "0x%02X", static_cast<unsigned>(*rec.nrc));
            if (n > 0) {
                const std::size_t n_clamped =
                    std::min<std::size_t>(static_cast<std::size_t>(n), sizeof(buf) - 1U);
                nrc.assign(buf, n_clamped);
            }
        }
        char ms_buf[32] = {};
        const int ms_n = std::snprintf(ms_buf, sizeof(ms_buf), "%.0fms", rec.ms);
        std::string_view ms_str = "0ms";
        if (ms_n > 0) {
            const std::size_t ms_clamped =
                std::min<std::size_t>(static_cast<std::size_t>(ms_n), sizeof(ms_buf) - 1U);
            ms_str = std::string_view(ms_buf, ms_clamped);
        }

        std::string line;
        line.reserve(64U + rec.what.size() + (rec.tx.size() + rec.rx.size()) * 3U);
        line += "FRAME ";
        line += rec.what;
        line += " tx=[";
        line += format_hex_bytes(rec.tx);
        line += "] rx=[";
        line += format_hex_bytes(rec.rx);
        line += "] nrc=";
        line += nrc;
        line += ' ';
        line += ms_str;
        capture_line(line);
    } catch (...) {
        // Best-effort flight recorder; never throw from callback.
    }
}

EcuIdentity decode_ecu_identity(
    std::span<const flash::IdentLid> lids,
    std::span<const std::uint8_t> raw_ident) {
    EcuIdentity id;

    const auto find_lid = [&](std::uint8_t lid) -> std::span<const std::uint8_t> {
        for (const auto& entry : lids) {
            if (entry.lid == lid) {
                return entry.data;
            }
        }
        return {};
    };

    // MED9.1 identification LIDs:
    // 0x92 = Bosch software number, 0x94 = Bosch hardware number,
    // 0x9B = VW part number + coding + component descriptor,
    // 0x9C = [degrade(byte0), attempts(byte1), counter(byte2), 0].
    const auto b92 = find_lid(0x92U);
    if (!b92.empty()) {
        id.bosch_sw = collapse_spaces(printable_ascii(b92, 0U, b92.size()));
    }
    const auto b94 = find_lid(0x94U);
    if (!b94.empty()) {
        id.bosch_hw = collapse_spaces(printable_ascii(b94, 0U, b94.size()));
    }

    const auto b9b = find_lid(0x9BU);
    if (!b9b.empty()) {
        const std::size_t head = std::min<std::size_t>(16U, b9b.size());
        const auto toks = split_spaces(collapse_spaces(printable_ascii(b9b, 0U, head)));
        if (!toks.empty()) {
            const std::string norm = diag::normalize_part_number(toks.at(0U));
            id.part_number = norm;
            if (!norm.empty()) {
                id.vw_sw = format_vag_number(norm);
            }
        }
        const std::string coding = toks.size() > 1U ? toks.at(1U) : std::string{};
        const std::string component = longest_printable_run(b9b, 18U);
        if (!component.empty() && !coding.empty()) {
            id.system_name = component + "     " + coding;
        } else if (!component.empty()) {
            id.system_name = component;
        } else {
            id.system_name = coding;
        }
    }

    if (id.part_number.empty() && !raw_ident.empty()) {
        const auto pns = proto::vw_part_numbers(raw_ident);
        if (!pns.empty()) {
            id.part_number = diag::normalize_part_number(pns.at(0U));
            if (id.vw_sw.empty() && !id.part_number.empty()) {
                id.vw_sw = format_vag_number(id.part_number);
            }
        }
    }

    const auto b9c = find_lid(0x9CU);
    const auto attempts = proto::read_u8(b9c, 1U);
    const auto counter = proto::read_u8(b9c, 2U);
    if (attempts.ok() && counter.ok()) {
        id.flash_counter = std::to_string(static_cast<unsigned>(attempts.value())) + " attempts, " +
                           std::to_string(static_cast<unsigned>(counter.value())) + " successful";
    } else if (attempts.ok()) {
        id.flash_counter = std::to_string(static_cast<unsigned>(attempts.value())) + " attempts";
    }

    return id;
}

bool has_any_identity_field(const EcuIdentity& id) noexcept {
    return !id.bosch_hw.empty() || !id.bosch_sw.empty() || !id.vw_sw.empty() ||
           !id.part_number.empty() || !id.system_name.empty() || !id.flash_counter.empty();
}

std::vector<FaultEntry> map_faults(std::span<const faults::FaultCode> codes) {
    std::vector<FaultEntry> out;
    out.reserve(codes.size());
    for (const auto& fc : codes) {
        FaultEntry entry;
        entry.code = fc.code;
        entry.status = fc.status;
        entry.sae_code = fc.sae_code;
        entry.vag_code = fc.vag_code;
        entry.status_bits = fc.status_bits;
        entry.description = fc.description;
        out.push_back(std::move(entry));
    }
    return out;
}

std::vector<MeasuringItem> map_available_measurements(
    const diag::DiagCatalog& catalog,
    diag::EngineFamily family) {
    const auto labels = catalog.unique_named_measurements(family);
    std::vector<MeasuringItem> out;
    out.reserve(labels.size());
    for (const auto& lbl : labels) {
        MeasuringItem item;
        item.group = lbl.group;
        item.field = lbl.field;
        item.name = lbl.name;
        item.unit = lbl.unit;
        item.spec = lbl.spec;
        out.push_back(std::move(item));
    }
    return out;
}

std::vector<std::uint8_t> derive_poll_groups(const CmdStartMeasuring& cmd) {
    std::vector<std::uint8_t> groups;
    const auto add_group = [&](std::uint8_t group) {
        if (group < 1U || group > 254U) {
            return;
        }
        if (std::find(groups.begin(), groups.end(), group) == groups.end()) {
            groups.push_back(group);
        }
    };
    if (cmd.items.empty()) {
        groups.reserve(cmd.groups.size());
        for (const std::uint8_t group : cmd.groups) {
            add_group(group);
        }
        return groups;
    }
    groups.reserve(cmd.items.size());
    for (const auto& item : cmd.items) {
        add_group(item.group);
    }
    return groups;
}

std::vector<MeasuringRow> build_watched_measuring_rows(
    std::span<const MeasuringItem> items,
    std::span<const diag::MeasuringGroup> sample,
    std::span<const MeasuringRow> prev_rows,
    const diag::DiagCatalog* catalog) {
    std::vector<MeasuringRow> rows;
    rows.reserve(items.size());
    for (std::size_t i = 0U; i < items.size(); ++i) {
        const auto& item = items[i];
        MeasuringRow row;
        row.group = item.group;
        row.field = item.field;
        row.name = item.name;
        row.spec = item.spec;

        bool matched = false;
        if (item.field >= 1U) {
            const std::size_t field_idx = static_cast<std::size_t>(item.field) - 1U;
            for (const auto& mg : sample) {
                if (mg.group == item.group && field_idx < mg.fields.size()) {
                    const auto& f = mg.fields.at(field_idx);
                    if (row.name.empty()) {
                        row.name = std::string(diag::default_label(f.raw_type));
                    }
                    row.value_text = diag::format_field_value(f, catalog);
                    std::string unit(diag::display_unit(f));
                    if (unit.empty() && !f.text.has_value() && !std::isnan(f.value) && !item.unit.empty()) {
                        unit = item.unit;
                    }
                    row.unit = std::move(unit);
                    matched = true;
                    break;
                }
            }
        }
        if (!matched && i < prev_rows.size() &&
            prev_rows[i].group == item.group && prev_rows[i].field == item.field) {
            if (row.name.empty()) {
                row.name = prev_rows[i].name;
            }
            row.value_text = prev_rows[i].value_text;
            row.unit = prev_rows[i].unit;
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

std::vector<MeasuringRow> build_measuring_rows(
    std::span<const diag::MeasuringGroup> sample,
    const diag::DiagCatalog* catalog,
    std::optional<diag::EngineFamily> family) {
    std::vector<MeasuringRow> rows;
    for (const auto& mg : sample) {
        for (std::size_t idx = 0U; idx < mg.fields.size(); ++idx) {
            const auto& f = mg.fields.at(idx);
            const auto field_num = static_cast<std::uint8_t>(idx + 1U);
            std::optional<diag::MeasuringLabel> label;
            if (catalog != nullptr && family.has_value()) {
                label = catalog->measuring_label(*family, mg.group, field_num);
            }

            MeasuringRow row;
            row.group = mg.group;
            row.field = field_num;
            if (label.has_value() && !label->name.empty()) {
                row.name = label->name;
            } else {
                row.name = std::string(diag::default_label(f.raw_type));
            }
            row.value_text = diag::format_field_value(f, catalog);

            std::string unit(diag::display_unit(f));
            if (unit.empty() && !f.text.has_value() && !std::isnan(f.value) && label.has_value() &&
                !label->unit.empty()) {
                unit = label->unit;
            }
            row.unit = std::move(unit);
            if (label.has_value()) {
                row.spec = label->spec;
            }
            rows.push_back(std::move(row));
        }
    }
    return rows;
}

Result<Bytes> read_exact_2mb_file(const std::filesystem::path& path) {
    std::error_code ec;
    const auto status = std::filesystem::status(path, ec);
    if (ec || !std::filesystem::is_regular_file(status)) {
        return Error::io("Could not open calibration file: " + path_to_utf8(path));
    }

    const auto file_sz = std::filesystem::file_size(path, ec);
    if (ec) {
        return Error::io("Could not read calibration file size: " + path_to_utf8(path));
    }
    if (file_sz != kExpectedBinSize) {
        return Error::invalid_input(
            "Expected a 2 MB (2,097,152 byte) MED9.1 binary, got " + std::to_string(file_sz) + " bytes.");
    }

    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        return Error::io("Could not open calibration file for reading: " + path_to_utf8(path));
    }

    std::string raw(kExpectedBinSize, '\0');
    file.read(raw.data(), static_cast<std::streamsize>(kExpectedBinSize));
    if (file.gcount() != static_cast<std::streamsize>(kExpectedBinSize)) {
        return Error::io("Short read while reading calibration file: " + path_to_utf8(path));
    }
    if (file.peek() != std::char_traits<char>::eof()) {
        return Error::invalid_input("Calibration file grew beyond 2 MB while reading.");
    }

    Bytes bytes;
    bytes.reserve(kExpectedBinSize);
    for (const char ch : raw) {
        bytes.push_back(static_cast<std::uint8_t>(static_cast<unsigned char>(ch)));
    }
    return bytes;
}

} // namespace med9::engine_private
