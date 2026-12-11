#pragma once

#include <string>
#include <vector>

namespace input_remapper {

/// Runs the input-remapper CLI / TUI entry point.
int run_cli(const std::vector<std::string>& args);

}  // namespace input_remapper
