#include "common/config.hpp"
#include "common/logger.hpp"
#include "daemon/daemon_app.hpp"

#include <csignal>
#include <print>
#include <string_view>

namespace {

void print_help() {
    std::println(
        "Usage: mouse-remapd [OPTIONS]\n\n"
        "High-performance evdev/uinput input remapping daemon for Ubuntu Wayland.\n\n"
        "Options:\n"
        "  --config <path>    Path to YAML config file (default: {})\n"
        "  --socket <path>    Path to Unix IPC socket (default: {})\n"
        "  --foreground       Log directly without systemd journal prefixes\n"
        "  --verbose          Enable debug logging\n"
        "  -h, --help         Show this help message and exit",
        umr::kDefaultConfigPath, umr::kDefaultSocketPath);
}

}  // namespace

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);
    umr::DaemonOptions opts;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        if (arg == "-h" || arg == "--help") {
            print_help();
            return 0;
        }
        if (arg == "--foreground") {
            opts.foreground = true;
        } else if (arg == "--verbose") {
            opts.verbose = true;
        } else if (arg == "--config" && i + 1 < argc) {
            opts.config_path = argv[++i];
        } else if (arg == "--socket" && i + 1 < argc) {
            opts.socket_path = argv[++i];
        } else {
            std::println(stderr, "Unknown or incomplete option: {}", arg);
            return 1;
        }
    }

    umr::set_log_level(opts.verbose ? umr::LogLevel::Debug : umr::LogLevel::Info);
    umr::set_systemd_mode(!opts.foreground);

    umr::DaemonApp app(opts);
    if (auto res = app.init(); !res) {
        umr::log_error("Initialization failed: {}", res.error());
        return 1;
    }

    return app.run();
}
