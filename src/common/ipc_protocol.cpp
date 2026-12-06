#include "common/ipc_protocol.hpp"

#include <charconv>
#include <format>
#include <sstream>

namespace umr::ipc {
namespace {

std::string_view trim_line(std::string_view sv) {
    while (!sv.empty() && (sv.back() == '\n' || sv.back() == '\r' || sv.back() == ' ')) {
        sv.remove_suffix(1);
    }
    while (!sv.empty() && sv.front() == ' ') {
        sv.remove_prefix(1);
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
    T val{};
    auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val, base);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        return std::unexpected(std::format("Invalid integer '{}'", sv));
    }
    return val;
}

}  // namespace

std::string sanitize_field(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char ch : text) {
        if (ch == '\t' || ch == '\n' || ch == '\r') {
            out.push_back(' ');
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

std::expected<Command, std::string> parse_command(std::string_view line) {
    line = trim_line(line);
    if (line.empty()) {
        return std::unexpected("Empty command");
    }

    size_t sp = line.find(' ');
    std::string_view verb = (sp == std::string_view::npos) ? line : line.substr(0, sp);
    std::string_view arg = (sp == std::string_view::npos) ? std::string_view{} : trim_line(line.substr(sp + 1));

    if (verb == "STATUS") {
        return Command{CommandKind::Status, std::string(arg)};
    }
    if (verb == "LIST_DEVICES") {
        return Command{CommandKind::ListDevices, std::string(arg)};
    }
    if (verb == "RELOAD") {
        return Command{CommandKind::Reload, std::string(arg)};
    }
    if (verb == "PAUSE") {
        return Command{CommandKind::Pause, std::string(arg)};
    }
    if (verb == "RESUME") {
        return Command{CommandKind::Resume, std::string(arg)};
    }
    if (verb == "CAPTURE_START") {
        return Command{CommandKind::CaptureStart, std::string(arg)};
    }
    if (verb == "CAPTURE_STOP") {
        return Command{CommandKind::CaptureStop, std::string(arg)};
    }
    if (verb == "MONITOR_START") {
        return Command{CommandKind::MonitorStart, std::string(arg)};
    }
    if (verb == "MONITOR_STOP") {
        return Command{CommandKind::MonitorStop, std::string(arg)};
    }

    return std::unexpected(std::format("Unknown command '{}'", verb));
}

std::string encode_command(CommandKind kind, std::string_view arg) {
    std::string_view verb;
    switch (kind) {
        case CommandKind::Status:
            verb = "STATUS";
            break;
        case CommandKind::ListDevices:
            verb = "LIST_DEVICES";
            break;
        case CommandKind::Reload:
            verb = "RELOAD";
            break;
        case CommandKind::Pause:
            verb = "PAUSE";
            break;
        case CommandKind::Resume:
            verb = "RESUME";
            break;
        case CommandKind::CaptureStart:
            verb = "CAPTURE_START";
            break;
        case CommandKind::CaptureStop:
            verb = "CAPTURE_STOP";
            break;
        case CommandKind::MonitorStart:
            verb = "MONITOR_START";
            break;
        case CommandKind::MonitorStop:
            verb = "MONITOR_STOP";
            break;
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
    if (payload.starts_with("OK ")) {
        payload.remove_prefix(3);
    }
    DaemonStatus st;
    for (auto part : split_tabs(payload)) {
        size_t eq = part.find('=');
        if (eq == std::string_view::npos) {
            return std::unexpected("Malformed status field");
        }
        auto key = part.substr(0, eq);
        auto val = part.substr(eq + 1);
        if (key == "paused") {
            st.paused = (val == "1" || val == "true");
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
    if (parts.size() < 8) {
        return std::unexpected("Malformed device info line");
    }
    auto vid = parse_int<uint16_t>(parts[2], 16);
    if (!vid) return std::unexpected(vid.error());
    auto pid = parse_int<uint16_t>(parts[3], 16);
    if (!pid) return std::unexpected(pid.error());

    DeviceInfo dev;
    dev.path = std::string(parts[0]);
    dev.name = std::string(parts[1]);
    dev.vendor_id = *vid;
    dev.product_id = *pid;
    dev.is_keyboard = (parts[4] == "1");
    dev.is_mouse = (parts[5] == "1");
    dev.grabbed = (parts[6] == "1");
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
    auto val = parse_int<int32_t>(parts[2]);
    if (!val) return std::unexpected(val.error());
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
    return MonitorEvent{std::string(parts[0]), std::string(parts[1]), std::string(parts[2])};
}

}  // namespace umr::ipc
