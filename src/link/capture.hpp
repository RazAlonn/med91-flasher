#pragma once

#include <string_view>

namespace med9 {

// Monotonic seconds since the first capture call in this process (one shared epoch for all threads).
[[nodiscard]] double capture_now_sec() noexcept;

// Append one timestamped line to $MED9_CAPTURE_PATH (or <temp>/med9_first_contact.log).
// Best-effort: never throws, never returns an error, keeps the handle open until the path changes,
// flushes every line, and stops appending past 64 MB.
void capture_line(std::string_view line) noexcept;

} // namespace med9
