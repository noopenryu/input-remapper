#include "tui/cli.hpp"

#include "common/config.hpp"
#include "tui/ipc_client.hpp"
#include "tui/tui_app.hpp"

#include <print>
#include <string_view>

#ifndef INPUT_REMAPPER_VERSION
#define INPUT_REMAPPER_VERSION "0.1.0"
#endif

namespace input_remapper {
namespace {

void print_help() {
    std::println(
        "Usage: input-remapper [COMMAND] [OPTIONS]\n\n"
        "Terminal UI & CLI for input-remapper (Ubuntu Wayland evdev/uinput).\n\n"
        "Commands:\n"
        "  tui (default)              Launch interactive Terminal UI\n"
        "  devices                    List physical input devices seen by daemon\n"
        "  status                     Show daemon status\n"
        "  reload                     Reload daemon configuration\n"
        "  validate <path>            Validate a YAML configuration file\n"
        "  pause                      Pause active remapping\n"
        "  resume                     Resume active remapping\n\n"
        "Options may appear before or after the command (--config/--socket\n"
        "also accept the --config=<path> form). For `reload`, --config is only\n"
        "forwarded if it names the daemon's currently configured file; the\n"
        "daemon rejects any other path.\n\n"
        "Options:\n"
        "  --config <path>            Config file path (default: {})\n"
        "  --socket <path>            Daemon IPC socket path (default: {})\n"
        "  --ignore-wayland-check     Allow TUI even if WAYLAND_DISPLAY is unset\n"
        "  -h, --help                 Show this help message\n"
        "  --version                  Show version",
        kDefaultConfigPath, kDefaultSocketPath);
}

bool starts_option(std::string_view s) { return s.size() > 1 && s.front() == '-'; }

}  // namespace

int run_cli(const std::vector<std::string>& args) {
    std::string command = "tui";
    bool have_command = false;
    std::string config_path(kDefaultConfigPath);
    std::string socket_path(kDefaultSocketPath);
    std::string positional;
    bool ignore_wayland = false;
    bool has_config_flag = false;

    auto take_value = [&](size_t& i, std::string_view flag) -> std::expected<std::string, std::string> {
        const std::string& arg = args[i];
        if (arg.starts_with(std::format("{}=", flag))) {
            std::string v = arg.substr(flag.size() + 1);
            if (v.empty()) return std::unexpected(std::format("{} requires a non-empty value", flag));
            return v;
        }
        if (i + 1 >= args.size() || starts_option(args[i + 1])) {
            return std::unexpected(std::format("{} requires a value", flag));
        }
        return args[++i];
    };

    for (size_t i = 0; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (arg == "-h" || arg == "--help") {
            print_help();
            return 0;
        }
        if (arg == "--version") {
            std::println("input-remapper {}", INPUT_REMAPPER_VERSION);
            return 0;
        }
        if (arg == "--ignore-wayland-check") {
            ignore_wayland = true;
        } else if (arg == "--config" || arg.starts_with("--config=")) {
            auto v = take_value(i, "--config");
            if (!v) { std::println(stderr, "Error: {}", v.error()); return 1; }
            config_path = *v;
            has_config_flag = true;
        } else if (arg == "--socket" || arg.starts_with("--socket=")) {
            auto v = take_value(i, "--socket");
            if (!v) { std::println(stderr, "Error: {}", v.error()); return 1; }
            socket_path = *v;
        } else if (!starts_option(arg)) {
            if (!have_command) {
                command = arg;
                have_command = true;
            } else if (positional.empty()) {
                positional = arg;
            } else {
                std::println(stderr, "Error: unexpected extra argument '{}'", arg);
                return 1;
            }
        } else {
            std::println(stderr, "Unknown or incomplete argument: {}", arg);
            return 1;
        }
    }

    if (!have_command) {
        command = "tui";
    }

    if (command == "tui") {
        if (!positional.empty()) {
            std::println(stderr, "Error: 'tui' takes no positional argument");
            return 1;
        }
        return run_tui(TuiOptions{config_path, socket_path, ignore_wayland});
    }

    if (command == "validate") {
        // An explicit positional and --config disagreeing is ambiguous: reject.
        if (!positional.empty() && has_config_flag && positional != config_path) {
            std::println(stderr, "Error: both positional path '{}' and --config '{}' given",
                         positional, config_path);
            return 1;
        }
        std::string target = positional.empty() ? config_path : positional;
        auto res = load_config(target);
        if (!res) {
            std::println(stderr, "INVALID '{}': {}", target, res.error());
            return 1;
        }
        size_t rule_total = 0;
        for (const auto& d : res->devices) {
            rule_total += d.mappings.size();
        }
        std::println("VALID '{}': {} device profile(s), {} mapping(s)",
                     target, res->devices.size(), rule_total);
        return 0;
    }

    if (!positional.empty()) {
        std::println(stderr, "Error: command '{}' takes no positional argument", command);
        return 1;
    }

    IpcClient client(socket_path);

    if (command == "status") {
        auto st = client.get_status();
        if (!st) {
            std::println(stderr, "Error: {}", st.error());
            return 1;
        }
        std::println("Status:           {}", st->paused ? "paused" : "active");
        std::println("Config:           {}", st->config_path);
        std::println("Uptime:           {}s", st->uptime_sec);
        std::println("Grabbed devices:  {}", st->active_devices);
        std::println("Events processed: {}", st->events_processed);
        return 0;
    }

    if (command == "devices") {
        auto devs = client.list_devices();
        if (!devs) {
            std::println(stderr, "Error: {}", devs.error());
            return 1;
        }
        if (devs->empty()) {
            std::println("No eligible keyboard/mouse devices detected.");
            return 0;
        }
        for (const auto& d : *devs) {
            std::println("{} | {} [{:04x}:{:04x}] | {}{} | grabbed={} | profile='{}'",
                         d.path, d.name, d.vendor_id, d.product_id,
                         d.is_keyboard ? "KBD " : "",
                         d.is_mouse ? "MOUSE" : "",
                         d.grabbed ? "yes" : "no",
                         d.matched_profile);
        }
        return 0;
    }

    if (command == "reload") {
        auto res = client.reload(has_config_flag ? config_path : std::string{});
        if (!res) {
            std::println(stderr, "Reload failed: {}", res.error());
            return 1;
        }
        std::println("Configuration reloaded.");
        return 0;
    }

    if (command == "pause") {
        auto res = client.set_paused(true);
        if (!res) {
            std::println(stderr, "Pause failed: {}", res.error());
            return 1;
        }
        std::println("Remapping paused.");
        return 0;
    }

    if (command == "resume") {
        auto res = client.set_paused(false);
        if (!res) {
            std::println(stderr, "Resume failed: {}", res.error());
            return 1;
        }
        std::println("Remapping resumed.");
        return 0;
    }

    std::println(stderr, "Unknown command '{}'. Run 'input-remapper --help' for usage.", command);
    return 1;
}

}  // namespace input_remapper
