#pragma once

#include "engine.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace med9::ui {

enum class Tone {
    Neutral,
    Ok,
    Warning,
    Error,
};

struct StyledText {
    std::string text;
    Tone tone = Tone::Neutral;
};

[[nodiscard]] StyledText format_cable_badge(const LinkSnapshot& link);

[[nodiscard]] StyledText format_cable_guidance(const LinkSnapshot& link);

[[nodiscard]] bool should_show_cable_picker(const LinkSnapshot& link) noexcept;

[[nodiscard]] StyledText format_voltage(const VoltageSnapshot& voltage);

[[nodiscard]] StyledText format_write_hint(const VoltageSnapshot& voltage);

[[nodiscard]] std::string display_or_dash(std::string_view text);

[[nodiscard]] std::string format_elapsed(double seconds, bool finished);

[[nodiscard]] std::string format_write_confirm(std::string_view filename, const ImageCheck& check);

[[nodiscard]] StyledText format_status_banner(const Snapshot& snap);

[[nodiscard]] std::string format_log_entry(const LogEntry& entry);

[[nodiscard]] bool has_new_warning_or_error(
    const std::vector<LogEntry>& log,
    std::size_t seen_count);

[[nodiscard]] std::vector<MeasuringItem> filter_measurements(
    const std::vector<MeasuringItem>& available,
    std::string_view query);

[[nodiscard]] std::string format_measuring_value(
    std::string_view value_text,
    std::string_view unit);

[[nodiscard]] std::string format_measuring_tsv(const std::vector<MeasuringRow>& rows);

[[nodiscard]] StyledText format_fault_status(const Snapshot& snap, bool has_read);

[[nodiscard]] std::string format_fault_report(
    const std::vector<FaultEntry>& faults,
    const FreezeFrameSnapshot& freeze,
    const EcuIdentity& identity,
    bool has_identity);

} // namespace med9::ui
