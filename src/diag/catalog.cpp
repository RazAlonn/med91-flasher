#include "catalog.hpp"

#include "json.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <limits>
#include <memory>
#include <set>

namespace med9::diag {

namespace {

constexpr std::uint32_t kMeasuringStatusKeyBase = 90000U;
constexpr std::uint32_t kFaultCodeKeyBase = 100000U;
constexpr std::uint32_t kMeasuringStatusCount = kFaultCodeKeyBase - kMeasuringStatusKeyBase;
constexpr std::uint32_t kFaultCodeKeyMax = 165535U;

struct FileCloser {
    void operator()(std::FILE* fp) const noexcept {
        if (fp != nullptr) {
            (void)std::fclose(fp);
        }
    }
};

[[nodiscard]] Result<std::string> read_text_file(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec) {
        return Error::io("Missing diagnostic catalog file: " + path.filename().string());
    }
    std::FILE* raw_fp = nullptr;
#ifdef _WIN32
    if (_wfopen_s(&raw_fp, path.c_str(), L"rb") != 0 || raw_fp == nullptr) {
        return Error::io("Unable to open diagnostic catalog file: " + path.filename().string());
    }
#else
    raw_fp = std::fopen(path.c_str(), "rb");
    if (raw_fp == nullptr) {
        return Error::io("Unable to open diagnostic catalog file: " + path.filename().string());
    }
#endif
    const std::unique_ptr<std::FILE, FileCloser> fp(raw_fp);

    // Use stdio fread + ferror because MSVC std::ifstream::read sets eofbit instead of badbit on OS read errors.
    std::string content;
    std::array<char, 4096> chunk{};
    for (;;) {
        const std::size_t got = std::fread(chunk.data(), 1U, chunk.size(), fp.get());
        if (got > 0U) {
            content.append(chunk.data(), got);
        }
        if (std::ferror(fp.get()) != 0) {
            return Error::io("Failed reading diagnostic catalog file: " + path.filename().string());
        }
        if (got < chunk.size()) {
            break;
        }
    }
    // Strip UTF-8 BOM if present.
    if (content.size() >= 3U &&
        static_cast<unsigned char>(content.at(0U)) == 0xEFU &&
        static_cast<unsigned char>(content.at(1U)) == 0xBBU &&
        static_cast<unsigned char>(content.at(2U)) == 0xBFU) {
        content.erase(0U, 3U);
    }
    return content;
}

[[nodiscard]] Result<nlohmann::json> parse_json_file(const std::filesystem::path& path) {
    MED9_TRY(text, read_text_file(path));
    nlohmann::json parsed = nlohmann::json::parse(text, nullptr, false);
    if (parsed.is_discarded()) {
        return Error::invalid_input("Malformed JSON in diagnostic catalog file: " + path.filename().string());
    }
    return parsed;
}

[[nodiscard]] Result<EngineFamily> parse_family(std::string_view value, std::string_view key) {
    if (value == "axx") {
        return EngineFamily::Axx;
    }
    if (value == "cdl") {
        return EngineFamily::Cdl;
    }
    return Error::invalid_input(
        "Unknown engine family \"" + std::string{value} + "\" for ECU key \"" + std::string{key} + "\"");
}

[[nodiscard]] constexpr std::uint16_t make_label_key(std::uint8_t group, std::uint8_t field) noexcept {
    return static_cast<std::uint16_t>(
        (static_cast<std::uint16_t>(group) << 8U) | static_cast<std::uint16_t>(field));
}

[[nodiscard]] Result<std::uint32_t> parse_decimal_u32(std::string_view text) {
    if (text.empty()) {
        return Error::invalid_input("Empty numeric key in fault_codes.json");
    }
    std::uint64_t acc = 0U;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') {
            return Error::invalid_input("Non-numeric key in fault_codes.json: \"" + std::string{text} + "\"");
        }
        const auto digit = static_cast<std::uint64_t>(ch - '0');
        acc = acc * 10U + digit;
        if (acc > static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max())) {
            return Error::invalid_input("Out-of-range key in fault_codes.json: \"" + std::string{text} + "\"");
        }
    }
    return static_cast<std::uint32_t>(acc);
}

[[nodiscard]] bool matches_wildcard(std::string_view pattern, std::string_view value) noexcept {
    if (value.size() > pattern.size()) {
        return false;
    }
    for (std::size_t i = 0U; i < value.size(); ++i) {
        const char p = pattern.at(i);
        if (p != '?' && p != value.at(i)) {
            return false;
        }
    }
    for (std::size_t i = value.size(); i < pattern.size(); ++i) {
        if (pattern.at(i) != '?') {
            return false;
        }
    }
    return true;
}

[[nodiscard]] Result<std::pair<std::unordered_map<std::uint16_t, MeasuringLabel>, std::vector<std::uint8_t>>>
load_measuring_file(const std::filesystem::path& path) {
    MED9_TRY(doc, parse_json_file(path));
    if (!doc.is_array() || doc.empty()) {
        return Error::invalid_input("Expected non-empty JSON array in " + path.filename().string());
    }

    std::unordered_map<std::uint16_t, MeasuringLabel> labels;
    labels.reserve(doc.size());
    std::set<std::uint8_t> group_set;

    for (std::size_t idx = 0U; idx < doc.size(); ++idx) {
        const nlohmann::json& item = doc.at(idx);
        if (!item.is_object()) {
            return Error::invalid_input(
                "Expected object entry at index " + std::to_string(idx) + " in " + path.filename().string());
        }
        if (!item.contains("group") || !item.contains("field") || !item.contains("name") ||
            !item.contains("unit") || !item.contains("spec")) {
            return Error::invalid_input(
                "Missing required field at index " + std::to_string(idx) + " in " + path.filename().string());
        }

        const nlohmann::json& j_group = item.at("group");
        const nlohmann::json& j_field = item.at("field");
        const nlohmann::json& j_name = item.at("name");
        const nlohmann::json& j_unit = item.at("unit");
        const nlohmann::json& j_spec = item.at("spec");

        if (!j_group.is_number_integer() || !j_field.is_number_integer() ||
            !j_name.is_string() || !j_unit.is_string() || !j_spec.is_string()) {
            return Error::invalid_input(
                "Invalid field type at index " + std::to_string(idx) + " in " + path.filename().string());
        }

        const auto group_val = j_group.get<std::int64_t>();
        const auto field_val = j_field.get<std::int64_t>();
        if (group_val < 1 || group_val > 255) {
            return Error::invalid_input(
                "Group out of range [1..255] at index " + std::to_string(idx) + " in " + path.filename().string());
        }
        if (field_val < 0 || field_val > 4) {
            return Error::invalid_input(
                "Field out of range [0..4] at index " + std::to_string(idx) + " in " + path.filename().string());
        }

        const auto group_u8 = static_cast<std::uint8_t>(group_val);
        const auto field_u8 = static_cast<std::uint8_t>(field_val);

        MeasuringLabel label;
        label.group = group_u8;
        label.field = field_u8;
        label.name = j_name.get<std::string>();
        label.unit = j_unit.get<std::string>();
        label.spec = j_spec.get<std::string>();

        labels.insert_or_assign(make_label_key(group_u8, field_u8), std::move(label));
        group_set.insert(group_u8);
    }

    std::vector<std::uint8_t> sorted_groups(group_set.begin(), group_set.end());
    return std::make_pair(std::move(labels), std::move(sorted_groups));
}

} // namespace

std::string_view engine_family_name(EngineFamily family) noexcept {
    switch (family) {
        case EngineFamily::Axx:
            return "axx";
        case EngineFamily::Cdl:
            return "cdl";
    }
    return "";
}

std::string normalize_part_number(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (const char ch : raw) {
        const auto uch = static_cast<unsigned char>(ch);
        if (uch <= 0x20U || uch == 0x7FU || ch == '-' || ch == '_') {
            continue;
        }
        out.push_back(static_cast<char>(std::toupper(uch)));
    }
    return out;
}

Result<DiagCatalog> DiagCatalog::load(const std::filesystem::path& data_dir) {
    DiagCatalog catalog;

    // 1. ecu_map.json
    {
        const auto path = data_dir / "ecu_map.json";
        MED9_TRY(doc, parse_json_file(path));
        if (!doc.is_object() || doc.empty()) {
            return Error::invalid_input("Expected non-empty JSON object in ecu_map.json");
        }
        catalog.exact_ecu_map_.reserve(doc.size());
        for (const auto& [raw_key, val] : doc.items()) {
            if (!val.is_string()) {
                return Error::invalid_input("Non-string engine family in ecu_map.json for key \"" + raw_key + "\"");
            }
            const std::string key = normalize_part_number(raw_key);
            if (key.empty()) {
                return Error::invalid_input("Empty ECU part-number key in ecu_map.json");
            }
            MED9_TRY(family, parse_family(val.get<std::string>(), raw_key));
            if (key.find('?') != std::string::npos) {
                catalog.wildcard_ecu_map_.emplace_back(key, family);
            } else {
                catalog.exact_ecu_map_.insert_or_assign(key, family);
            }
        }
    }

    // 2. measuring_axx.json
    {
        MED9_TRY(loaded, load_measuring_file(data_dir / "measuring_axx.json"));
        catalog.axx_.labels = std::move(loaded.first);
        catalog.axx_.sorted_groups = std::move(loaded.second);
    }

    // 3. measuring_cdl.json
    {
        MED9_TRY(loaded, load_measuring_file(data_dir / "measuring_cdl.json"));
        catalog.cdl_.labels = std::move(loaded.first);
        catalog.cdl_.sorted_groups = std::move(loaded.second);
    }

    // 4. fault_codes.json
    {
        const auto path = data_dir / "fault_codes.json";
        MED9_TRY(doc, parse_json_file(path));
        if (!doc.is_object() || doc.empty()) {
            return Error::invalid_input("Expected non-empty JSON object in fault_codes.json");
        }
        catalog.fault_codes_.reserve(doc.size());
        for (const auto& [raw_key, val] : doc.items()) {
            if (!val.is_string()) {
                return Error::invalid_input("Non-string description in fault_codes.json for key \"" + raw_key + "\"");
            }
            MED9_TRY(code, parse_decimal_u32(raw_key));
            if (code < kMeasuringStatusKeyBase || code > kFaultCodeKeyMax) {
                return Error::invalid_input(
                    "Key out of range [90000..165535] in fault_codes.json: \"" + raw_key + "\"");
            }
            catalog.fault_codes_.insert_or_assign(code, val.get<std::string>());
        }
    }

    return catalog;
}

const DiagCatalog::FamilyTable& DiagCatalog::table_for(EngineFamily family) const noexcept {
    switch (family) {
        case EngineFamily::Axx:
            return axx_;
        case EngineFamily::Cdl:
            return cdl_;
    }
    return cdl_;
}

std::optional<EngineFamily> DiagCatalog::engine_family(std::string_view part_number) const {
    const std::string norm = normalize_part_number(part_number);
    if (norm.empty()) {
        return std::nullopt;
    }
    if (const auto it = exact_ecu_map_.find(norm); it != exact_ecu_map_.end()) {
        return it->second;
    }
    for (const auto& [pattern, family] : wildcard_ecu_map_) {
        if (matches_wildcard(pattern, norm)) {
            return family;
        }
    }
    return std::nullopt;
}

std::optional<MeasuringLabel> DiagCatalog::measuring_label(
    EngineFamily family,
    std::uint8_t group,
    std::uint8_t field) const {
    const FamilyTable& tbl = table_for(family);
    const auto it = tbl.labels.find(make_label_key(group, field));
    if (it == tbl.labels.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::string_view DiagCatalog::group_title(EngineFamily family, std::uint8_t group) const noexcept {
    const FamilyTable& tbl = table_for(family);
    const auto it = tbl.labels.find(make_label_key(group, 0U));
    if (it == tbl.labels.end()) {
        return "";
    }
    return it->second.name;
}

std::span<const std::uint8_t> DiagCatalog::groups(EngineFamily family) const noexcept {
    return table_for(family).sorted_groups;
}

std::vector<MeasuringLabel> DiagCatalog::unique_named_measurements(EngineFamily family) const {
    const FamilyTable& tbl = table_for(family);
    std::vector<MeasuringLabel> fields;
    fields.reserve(tbl.labels.size());
    for (const auto& [key, label] : tbl.labels) {
        (void)key;
        if (label.field < 1U || label.field > 4U) {
            continue;
        }
        const bool has_non_ws = std::any_of(label.name.begin(), label.name.end(), [](char ch) {
            return std::isspace(static_cast<unsigned char>(ch)) == 0;
        });
        if (!has_non_ws) {
            continue;
        }
        fields.push_back(label);
    }

    // Order by (group, field) first so deduplication deterministically picks the lowest block.
    std::sort(fields.begin(), fields.end(), [](const MeasuringLabel& a, const MeasuringLabel& b) {
        if (a.group != b.group) {
            return a.group < b.group;
        }
        return a.field < b.field;
    });

    const auto lower_trimmed = [](std::string_view s) {
        std::size_t start = 0U;
        while (start < s.size() && std::isspace(static_cast<unsigned char>(s.at(start))) != 0) {
            ++start;
        }
        std::size_t end = s.size();
        while (end > start && std::isspace(static_cast<unsigned char>(s.at(end - 1U))) != 0) {
            --end;
        }
        std::string out;
        out.reserve(end - start);
        for (std::size_t i = start; i < end; ++i) {
            out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(s.at(i)))));
        }
        return out;
    };

    std::vector<MeasuringLabel> unique;
    unique.reserve(fields.size());
    std::set<std::string> seen;
    for (auto& label : fields) {
        const std::string key = lower_trimmed(label.name);
        if (seen.insert(key).second) {
            unique.push_back(std::move(label));
        }
    }

    std::sort(unique.begin(), unique.end(), [&](const MeasuringLabel& a, const MeasuringLabel& b) {
        const std::string ka = lower_trimmed(a.name);
        const std::string kb = lower_trimmed(b.name);
        if (ka != kb) {
            return ka < kb;
        }
        if (a.group != b.group) {
            return a.group < b.group;
        }
        return a.field < b.field;
    });

    return unique;
}

std::optional<std::string_view> DiagCatalog::measuring_status(std::uint16_t raw_ab16) const noexcept {
    if (static_cast<std::uint32_t>(raw_ab16) >= kMeasuringStatusCount) {
        return std::nullopt;
    }
    const std::uint32_t key = kMeasuringStatusKeyBase + static_cast<std::uint32_t>(raw_ab16);
    const auto it = fault_codes_.find(key);
    if (it == fault_codes_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::optional<std::string_view> DiagCatalog::fault_description(std::uint16_t code16) const noexcept {
    const std::uint32_t key = kFaultCodeKeyBase + static_cast<std::uint32_t>(code16);
    const auto it = fault_codes_.find(key);
    if (it == fault_codes_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::size_t DiagCatalog::measuring_entry_count(EngineFamily family) const noexcept {
    return table_for(family).labels.size();
}

} // namespace med9::diag
