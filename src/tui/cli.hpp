#pragma once

#include <string>
#include <vector>

namespace umr {

/// Runs the mouse-remap CLI / TUI entry point.
int run_cli(const std::vector<std::string>& args);

}  // namespace umr
