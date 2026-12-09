#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace med9 {

struct J2534Driver {
    std::string name;
    std::string dll_path;

    [[nodiscard]] friend bool operator==(const J2534Driver&, const J2534Driver&) = default;
};

// Enumerates installed 32-bit SAE J2534-1 v04.04 drivers under
// HKLM\SOFTWARE\PassThruSupport.04.04 (32-bit view) whose FunctionLibrary exists on disk.
// OpenPort 2.0 drivers (op20pt32.dll) are sorted first.
[[nodiscard]] std::vector<J2534Driver> discover_j2534_drivers();

// Deduplicates (case-insensitive dll_path) and sorts drivers with OpenPort 2.0 first.
[[nodiscard]] std::vector<J2534Driver> sort_j2534_drivers(std::vector<J2534Driver> drivers);

// Returns true when dll_path points to an existing regular file on disk.
[[nodiscard]] bool driver_dll_exists(std::string_view dll_path) noexcept;

} // namespace med9
