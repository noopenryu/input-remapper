#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

namespace input_remapper::ipc {

struct DaemonStatus {
    bool paused{false};
    std::string config_path;
    uint64_t uptime_sec{0};
    size_t active_devices{0};
    uint64_t events_processed{0};
};

struct DeviceInfo {
    std::string path;
    std::string name;
    uint16_t vendor_id{0};
    uint16_t product_id{0};
    bool is_keyboard{false};
    bool is_mouse{false};
    bool grabbed{false};
    std::string matched_profile;
};

struct CaptureEvent {
    std::string device_name;
    std::string key_name;
    int32_t value{0};
};

struct MonitorEvent {
    std::string device_name;
    std::string input_desc;
    std::string output_desc;
};

enum class CommandKind : uint8_t {
    Status,
    ListDevices,
    Reload,
    Pause,
    Resume,
    CaptureStart,
    CaptureStop,
    MonitorStart,
    MonitorStop,
};

struct Command {
    CommandKind kind{CommandKind::Status};
    std::string arg;
};

/// Parses a single client command line (without trailing newline).
std::expected<Command, std::string> parse_command(std::string_view line);

/// Encodes a command into a single newline-terminated wire line.
std::string encode_command(CommandKind kind, std::string_view arg = {});

/// Encodes/decodes DaemonStatus payload (after "OK ").
std::string encode_status(const DaemonStatus& st);
std::expected<DaemonStatus, std::string> decode_status(std::string_view payload);

/// Encodes/decodes a single DeviceInfo line inside BEGIN DEVICES ... END.
std::string encode_device_info(const DeviceInfo& dev);
std::expected<DeviceInfo, std::string> decode_device_info(std::string_view line);

/// Encodes/decodes streaming CAPTURE lines.
std::string encode_capture_event(const CaptureEvent& ev);
std::expected<CaptureEvent, std::string> decode_capture_event(std::string_view line);

/// Encodes/decodes streaming MONITOR lines.
std::string encode_monitor_event(const MonitorEvent& ev);
std::expected<MonitorEvent, std::string> decode_monitor_event(std::string_view line);

/// Replaces tabs and newlines in fields to preserve line-based framing.
std::string sanitize_field(std::string_view text);

}  // namespace input_remapper::ipc
