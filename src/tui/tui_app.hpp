#pragma once

#include "common/config.hpp"

#include <string>

namespace input_remapper {

struct TuiOptions {
    std::string config_path{kDefaultConfigPath};
    std::string socket_path{kDefaultSocketPath};
    bool ignore_wayland_check{false};
};

/// Runs the FTXUI Terminal UI. Returns process exit code.
int run_tui(const TuiOptions& opts);

/// Returns true if the current environment appears to be a Wayland session.
bool is_wayland_session();

}  // namespace input_remapper
