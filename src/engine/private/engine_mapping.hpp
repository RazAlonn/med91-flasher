#pragma once

#include "catalog.hpp"
#include "engine.hpp"
#include "faults.hpp"
#include "flasher.hpp"
#include "link.hpp"
#include "measuring.hpp"
#include "result.hpp"
#include "transport.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace med9::engine_private {

[[nodiscard]] bool voltage_allows_write(const VoltageSnapshot& v) noexcept;

[[nodiscard]] UiGates compute_gates(
    Activity activity,
    const VoltageSnapshot& voltage,
    bool abort_pending) noexcept;

[[nodiscard]] CableState to_cable_state(LinkHealth health) noexcept;
[[nodiscard]] LinkSnapshot to_link_snapshot(const LinkStatus& status);
[[nodiscard]] VoltageSnapshot to_voltage_snapshot(const VoltageReading& reading);

[[nodiscard]] Result<std::filesystem::path> path_from_utf8(std::string_view utf8);
[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path);

[[nodiscard]] LogLevel classify_log_level(std::string_view text) noexcept;
void capture_frame_record(const flash::FrameRecord& rec) noexcept;

[[nodiscard]] EcuIdentity decode_ecu_identity(
    std::span<const flash::IdentLid> lids,
    std::span<const std::uint8_t> raw_ident);

[[nodiscard]] bool has_any_identity_field(const EcuIdentity& id) noexcept;

[[nodiscard]] std::vector<FaultEntry> map_faults(std::span<const faults::FaultCode> codes);

[[nodiscard]] std::vector<MeasuringItem> map_available_measurements(
    const diag::DiagCatalog& catalog,
    diag::EngineFamily family);

[[nodiscard]] std::vector<std::uint8_t> derive_poll_groups(const CmdStartMeasuring& cmd);

[[nodiscard]] std::vector<MeasuringRow> build_watched_measuring_rows(
    std::span<const MeasuringItem> items,
    std::span<const diag::MeasuringGroup> sample,
    std::span<const MeasuringRow> prev_rows,
    const diag::DiagCatalog* catalog);

[[nodiscard]] std::vector<MeasuringRow> build_measuring_rows(
    std::span<const diag::MeasuringGroup> sample,
    const diag::DiagCatalog* catalog,
    std::optional<diag::EngineFamily> family);

[[nodiscard]] Result<Bytes> read_exact_2mb_file(const std::filesystem::path& path);

} // namespace med9::engine_private
