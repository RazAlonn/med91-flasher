#pragma once

#include <optional>
#include <string>

namespace med9::link_private {

// Returns the UTF-8 value of the environment variable when present and non-empty.
[[nodiscard]] std::optional<std::string> get_env(const char* name);

// Returns true when the environment variable is present and non-empty.
[[nodiscard]] bool env_var_is_set(const char* name) noexcept;

} // namespace med9::link_private
