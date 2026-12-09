#pragma once

#include "result.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace med9::diag {

enum class EngineFamily {
    Axx,
    Cdl,
};

[[nodiscard]] std::string_view engine_family_name(EngineFamily family) noexcept;

struct MeasuringLabel {
    std::uint8_t group = 0U;
    std::uint8_t field = 0U; // 0 = group title ("General"), 1..4 = displayed fields F0..F3
    std::string name;
    std::string unit;
    std::string spec;

    [[nodiscard]] friend bool operator==(const MeasuringLabel&, const MeasuringLabel&) = default;
};

// Normalize a VW part number (strip spaces, hyphens, underscores, control chars; uppercase ASCII).
[[nodiscard]] std::string normalize_part_number(std::string_view raw);

// Plain UTF-8 diagnostic catalog loaded from `data/*.json` beside med91-flasher.exe:
// - ecu_map.json: normalized VW part number -> EngineFamily (exact + '?' wildcard patterns)
// - measuring_axx.json & measuring_cdl.json: { group, field, name, unit, spec }
// - fault_codes.json: measuring status strings (ab16 + 90000) & fault descriptions (code16 + 100000)
class DiagCatalog {
public:
    [[nodiscard]] static Result<DiagCatalog> load(const std::filesystem::path& data_dir);

    // Resolve normalized VW part number (exact match first, then '?' wildcard patterns).
    [[nodiscard]] std::optional<EngineFamily> engine_family(std::string_view part_number) const;

    // Look up a measuring label entry (field 0 = group title, 1..4 = F0..F3).
    [[nodiscard]] std::optional<MeasuringLabel> measuring_label(
        EngineFamily family,
        std::uint8_t group,
        std::uint8_t field) const;

    // Group title (field 0 name), or empty string_view if not defined.
    [[nodiscard]] std::string_view group_title(EngineFamily family, std::uint8_t group) const noexcept;

    // Sorted unique group numbers defined for the given engine family.
    [[nodiscard]] std::span<const std::uint8_t> groups(EngineFamily family) const noexcept;

    // Deduplicated field labels (fields 1..4) for the given engine family, sorted alphabetically by name.
    // When the same measurement name appears in multiple blocks, the lowest (group, field) is kept.
    [[nodiscard]] std::vector<MeasuringLabel> unique_named_measurements(EngineFamily family) const;

    // Look up a type 0x25 measuring status string at key (ab16 + 90000).
    [[nodiscard]] std::optional<std::string_view> measuring_status(std::uint16_t raw_ab16) const noexcept;

    // Look up a fault description at key (code16 + 100000).
    [[nodiscard]] std::optional<std::string_view> fault_description(std::uint16_t code16) const noexcept;

    [[nodiscard]] std::size_t ecu_map_size() const noexcept {
        return exact_ecu_map_.size() + wildcard_ecu_map_.size();
    }
    [[nodiscard]] std::size_t measuring_entry_count(EngineFamily family) const noexcept;
    [[nodiscard]] std::size_t fault_code_count() const noexcept { return fault_codes_.size(); }

private:
    struct FamilyTable {
        std::unordered_map<std::uint16_t, MeasuringLabel> labels;
        std::vector<std::uint8_t> sorted_groups;
    };

    [[nodiscard]] const FamilyTable& table_for(EngineFamily family) const noexcept;

    std::unordered_map<std::string, EngineFamily> exact_ecu_map_;
    std::vector<std::pair<std::string, EngineFamily>> wildcard_ecu_map_;
    FamilyTable axx_;
    FamilyTable cdl_;
    std::unordered_map<std::uint32_t, std::string> fault_codes_;
};

} // namespace med9::diag
