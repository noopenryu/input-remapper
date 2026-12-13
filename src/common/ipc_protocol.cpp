#include "common/ipc_protocol.hpp"

#include <charconv>
#include <format>
#include <set>

namespace input_remapper::ipc {
namespace {

/// Trims only trailing CR/LF (line terminators). Trailing spaces are data
/// (a final field may legitimately end in one) and must not be stripped.
std::string_view trim_line(std::string_view sv) {
    while (!sv.empty() && (sv.back() == '\n' || sv.back() == '\r')) {
        sv.remove_suffix(1);
    }
    return sv;
}

std::vector<std::string_view> split_tabs(std::string_view sv) {
    std::vector<std::string_view> parts;
    size_t pos = 0;
    while (pos <= sv.size()) {
        size_t tab = sv.find('\t', pos);
        if (tab == std::string_view::npos) {
            parts.push_back(sv.substr(pos));
            break;
        }
        parts.push_back(sv.substr(pos, tab - pos));
        pos = tab + 1;
    }
    return parts;
}

template <typename T>
std::expected<T, std::string> parse_int(std::string_view sv, int base = 10) {
    if (sv.empty()) {
        return std::unexpected("Invalid integer ''");
    }
    T val{};
    auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val, base);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        return std::unexpected(std::format("Invalid integer '{}'", sv));
    }
    return val;
}

std::expected<bool, std::string> parse_bool01(std::string_view sv, std::string_view field) {
    if (sv == "0") return false;
    if (sv == "1") return true;
    return std::unexpected(std::format("Invalid boolean '{}' for '{}'", sv, field));
}

bool has_control(std::string_view sv) {
    for (char ch : sv) {
        unsigned char c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c == 0x7f) return true;
    }
    return false;
}

std::string_view trim_spaces(std::string_view sv) {
    while (!sv.empty() && sv.front() == ' ') sv.remove_prefix(1);
    return sv;
}

}  // namespace

std::string sanitize_field(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        // Tab/CR/LF would break framing; other C0/C1 controls and DEL (incl.
        // ESC and UTF-8 2-byte C1 sequences U+0080..U+009F) enable terminal/log
        // injection and must not reach the wire (M10).
        if (c < 0x20 || c == 0x7f) {
            out.push_back(' ');
        } else if (c == 0xC2 && i + 1 < text.size()) {
            unsigned char next = static_cast<unsigned char>(text[i + 1]);
            if (next >= 0x80 && next <= 0x9F) {
                out.push_back(' ');
                ++i;
            } else {
                out.push_back(text[i]);
            }
        } else {
            out.push_back(text[i]);
        }
    }
    return out;
}

std::expected<Command, std::string> parse_command(std::string_view line) {
    line = trim_line(line);
    line = trim_spaces(line);
    if (line.empty()) {
        return std::unexpected("Empty command");
    }
    if (has_control(line)) {
        return std::unexpected("Command contains control characters");
    }

    size_t sp = line.find(' ');
    std::string_view verb = (sp == std::string_view::npos) ? line : line.substr(0, sp);
    std::string_view arg = (sp == std::string_view::npos) ? std::string_view{} : trim_spaces(line.substr(sp + 1));
    // NOTE: trailing spaces in `arg` are preserved (only the line terminator
    // was trimmed); a path ending in a space stays intact.

    auto no_arg = [&](CommandKind kind) -> std::expected<Command, std::string> {
        if (!arg.empty()) {
            return std::unexpected(std::format("Command '{}' takes no argument", verb));
        }
        return Command{kind, {}};
    };

    if (verb == "STATUS") return no_arg(CommandKind::Status);
    if (verb == "LIST_DEVICES") return no_arg(CommandKind::ListDevices);
    if (verb == "RELOAD") {
        // RELOAD is the only verb that takes an (optional) argument: the
        // config path, empty meaning "the daemon's configured path". Whether
        // a given path is acceptable is a daemon-side policy decision.
        return Command{CommandKind::Reload, std::string(arg)};
    }
    if (verb == "PAUSE") return no_arg(CommandKind::Pause);
    if (verb == "RESUME") return no_arg(CommandKind::Resume);
    if (verb == "CAPTURE_START") return no_arg(CommandKind::CaptureStart);
    if (verb == "CAPTURE_STOP") return no_arg(CommandKind::CaptureStop);
    if (verb == "MONITOR_START") return no_arg(CommandKind::MonitorStart);
    if (verb == "MONITOR_STOP") return no_arg(CommandKind::MonitorStop);

    return std::unexpected(std::format("Unknown command '{}'", sanitize_field(verb)));
}

std::string encode_command(CommandKind kind, std::string_view arg) {
    std::string_view verb;
    switch (kind) {
        case CommandKind::Status: verb = "STATUS"; break;
        case CommandKind::ListDevices: verb = "LIST_DEVICES"; break;
        case CommandKind::Reload: verb = "RELOAD"; break;
        case CommandKind::Pause: verb = "PAUSE"; break;
        case CommandKind::Resume: verb = "RESUME"; break;
        case CommandKind::CaptureStart: verb = "CAPTURE_START"; break;
        case CommandKind::CaptureStop: verb = "CAPTURE_STOP"; break;
        case CommandKind::MonitorStart: verb = "MONITOR_START"; break;
        case CommandKind::MonitorStop: verb = "MONITOR_STOP"; break;
    }
    if (arg.empty()) {
        return std::format("{}\n", verb);
    }
    return std::format("{} {}\n", verb, sanitize_field(arg));
}

std::string encode_status(const DaemonStatus& st) {
    return std::format("OK paused={}\tuptime={}\tdevices={}\tevents={}\tconfig={}\n",
                       st.paused ? 1 : 0, st.uptime_sec, st.active_devices, st.events_processed,
                       sanitize_field(st.config_path));
}

std::expected<DaemonStatus, std::string> decode_status(std::string_view payload) {
    payload = trim_line(payload);
    if (!payload.starts_with("OK ")) {
        return std::unexpected("Status response missing 'OK ' prefix");
    }
    payload.remove_prefix(3);
    if (payload.empty()) {
        return std::unexpected("Empty status payload");
    }

    DaemonStatus st;
    std::set<std::string_view> seen;
    for (auto part : split_tabs(payload)) {
        size_t eq = part.find('=');
        if (eq == std::string_view::npos || eq == 0) {
            return std::unexpected("Malformed status field");
        }
        auto key = part.substr(0, eq);
        auto val = part.substr(eq + 1);
        if (!seen.insert(key).second) {
            return std::unexpected(std::format("Duplicate status field '{}'", key));
        }
        if (key == "paused") {
            auto parsed = parse_bool01(val, "paused");
            if (!parsed) return std::unexpected(parsed.error());
            st.paused = *parsed;
        } else if (key == "uptime") {
            auto parsed = parse_int<uint64_t>(val);
            if (!parsed) return std::unexpected(parsed.error());
            st.uptime_sec = *parsed;
        } else if (key == "devices") {
            auto parsed = parse_int<size_t>(val);
            if (!parsed) return std::unexpected(parsed.error());
            st.active_devices = *parsed;
        } else if (key == "events") {
            auto parsed = parse_int<uint64_t>(val);
            if (!parsed) return std::unexpected(parsed.error());
            st.events_processed = *parsed;
        } else if (key == "config") {
            st.config_path = std::string(val);
        } else {
            return std::unexpected(std::format("Unknown status field '{}'", key));
        }
    }
    for (std::string_view required : {"paused", "uptime", "devices", "events", "config"}) {
        if (!seen.contains(required)) {
            return std::unexpected(std::format("Missing status field '{}'", required));
        }
    }
    return st;
}

std::string encode_device_info(const DeviceInfo& dev) {
    return std::format("{}\t{}\t{:04x}\t{:04x}\t{}\t{}\t{}\t{}\n",
                       sanitize_field(dev.path), sanitize_field(dev.name),
                       dev.vendor_id, dev.product_id,
                       dev.is_keyboard ? 1 : 0, dev.is_mouse ? 1 : 0,
                       dev.grabbed ? 1 : 0, sanitize_field(dev.matched_profile));
}

std::expected<DeviceInfo, std::string> decode_device_info(std::string_view line) {
    line = trim_line(line);
    auto parts = split_tabs(line);
    if (parts.size() != 8) {
        return std::unexpected(
            std::format("Malformed device info line ({} fields, expected 8)", parts.size()));
    }
    auto vid = parse_int<uint16_t>(parts[2], 16);
    if (!vid) return std::unexpected(vid.error());
    auto pid = parse_int<uint16_t>(parts[3], 16);
    if (!pid) return std::unexpected(pid.error());
    auto kbd = parse_bool01(parts[4], "is_keyboard");
    if (!kbd) return std::unexpected(kbd.error());
    auto mouse = parse_bool01(parts[5], "is_mouse");
    if (!mouse) return std::unexpected(mouse.error());
    auto grabbed = parse_bool01(parts[6], "grabbed");
    if (!grabbed) return std::unexpected(grabbed.error());

    DeviceInfo dev;
    dev.path = std::string(parts[0]);
    dev.name = std::string(parts[1]);
    dev.vendor_id = *vid;
    dev.product_id = *pid;
    dev.is_keyboard = *kbd;
    dev.is_mouse = *mouse;
    dev.grabbed = *grabbed;
    dev.matched_profile = std::string(parts[7]);
    return dev;
}

std::string encode_capture_event(const CaptureEvent& ev) {
    return std::format("CAPTURE {}\t{}\t{}\n",
                       sanitize_field(ev.device_name), sanitize_field(ev.key_name), ev.value);
}

std::expected<CaptureEvent, std::string> decode_capture_event(std::string_view line) {
    line = trim_line(line);
    if (!line.starts_with("CAPTURE ")) {
        return std::unexpected("Not a CAPTURE event");
    }
    line.remove_prefix(8);
    auto parts = split_tabs(line);
    if (parts.size() != 3) {
        return std::unexpected("Malformed CAPTURE line");
    }
    if (parts[0].empty() || parts[1].empty()) {
        return std::unexpected("Malformed CAPTURE line (empty field)");
    }
    auto val = parse_int<int32_t>(parts[2]);
    if (!val) return std::unexpected(val.error());
    if (*val < 0 || *val > 2) {
        return std::unexpected(std::format("CAPTURE value out of range: {}", *val));
    }
    return CaptureEvent{std::string(parts[0]), std::string(parts[1]), *val};
}

std::string encode_monitor_event(const MonitorEvent& ev) {
    return std::format("MONITOR {}\t{}\t{}\n",
                       sanitize_field(ev.device_name),
                       sanitize_field(ev.input_desc),
                       sanitize_field(ev.output_desc));
}

std::expected<MonitorEvent, std::string> decode_monitor_event(std::string_view line) {
    line = trim_line(line);
    if (!line.starts_with("MONITOR ")) {
        return std::unexpected("Not a MONITOR event");
    }
    line.remove_prefix(8);
    auto parts = split_tabs(line);
    if (parts.size() != 3) {
        return std::unexpected("Malformed MONITOR line");
    }
    if (parts[0].empty() || parts[1].empty()) {
        return std::unexpected("Malformed MONITOR line (empty field)");
    }
    return MonitorEvent{std::string(parts[0]), std::string(parts[1]), std::string(parts[2])};
}

}  // namespace input_remapper::ipc
