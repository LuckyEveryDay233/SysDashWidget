#pragma once

#include <filesystem>

namespace sysdash::startup {

enum class State { Off, On, OtherCopy, Unavailable };

// The settings dialog supplies an isolated path during hidden diagnostics.
[[nodiscard]] std::filesystem::path UserShortcut();
[[nodiscard]] State Read(const std::filesystem::path& shortcut);
[[nodiscard]] bool SetEnabled(const std::filesystem::path& shortcut, bool enabled);

} // namespace sysdash::startup
