#include "common/config.hpp"
#include "common/logger.hpp"
#include "daemon/daemon_app.hpp"

#include <csignal>
#include <expected>
#include <print>
#include <string_view>
#include <vector>

#ifndef UMR_VERSION
#define UMR_VERSION "0.1.0"
#endif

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
        "  --version          Show version and exit\n"
        "  -h, --help         Show this help message and exit",
        umr::kDefaultConfigPath, umr::kDefaultSocketPath);
}

bool starts_option(std::string_view s) { return s.size() > 1 && s.front() == '-'; }

}  // namespace

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);
    umr::DaemonOptions opts;
    std::vector<std::string_view> args(argv + 1, argv + argc);
    for (size_t i = 0; i < args.size(); ++i) {
        std::string_view arg = args[i];
        auto take_value = [&](std::string_view flag) -> std::expected<std::string, std::string> {
            if (arg.starts_with(std::format("{}=", flag))) {
                std::string v(arg.substr(flag.size() + 1));
                if (v.empty()) return std::unexpected(std::format("{} requires a non-empty value", flag));
                return v;
            }
            if (i + 1 >= args.size() || starts_option(args[i + 1])) {
                return std::unexpected(std::format("{} requires a value", flag));
            }
            return std::string(args[++i]);
        };

        if (arg == "-h" || arg == "--help") {
            print_help();
            return 0;
        }
        if (arg == "--version") {
            std::println("mouse-remapd {}", UMR_VERSION);
            return 0;
        }
        if (arg == "--foreground") {
            opts.foreground = true;
        } else if (arg == "--verbose") {
            opts.verbose = true;
        } else if (arg == "--config" || arg.starts_with("--config=")) {
            auto v = take_value("--config");
            if (!v) { std::println(stderr, "Error: {}", v.error()); return 1; }
            opts.config_path = *v;
        } else if (arg == "--socket" || arg.starts_with("--socket=")) {
            auto v = take_value("--socket");
            if (!v) { std::println(stderr, "Error: {}", v.error()); return 1; }
            opts.socket_path = *v;
        } else {
            std::println(stderr, "Unknown or incomplete option: {}", arg);
            return 1;
        }
    }

    umr::set_log_level(opts.verbose ? umr::LogLevel::Debug : umr::LogLevel::Info);
    umr::set_systemd_mode(!opts.foreground);

    try {
        umr::DaemonApp app(opts);
        if (auto res = app.init(); !res) {
            umr::log_error("Initialization failed: {}", res.error());
            return 1;
        }
        return app.run();
    } catch (const std::exception& e) {
        umr::log_error("Fatal exception: {}", e.what());
        return 1;
    } catch (...) {
        umr::log_error("Fatal unknown exception");
        return 1;
    }
}
