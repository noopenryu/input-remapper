#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace input_remapper {

inline constexpr std::string_view kDefaultConfigPath = "/etc/input-remapper/config.yaml";
inline constexpr std::string_view kDefaultSocketPath = "/run/input-remapper/daemon.sock";

enum class TriggerMode : uint8_t {
    Hold = 0,
    Tap = 1,
};

struct MappingRule {
    std::vector<uint16_t> from;
    std::vector<uint16_t> to;
    TriggerMode mode{TriggerMode::Hold};
    std::string description;

    bool operator==(const MappingRule&) const = default;
};

struct DeviceProfile {
    std::string name;
    std::optional<uint16_t> vendor_id;
    std::optional<uint16_t> product_id;
    bool enabled{true};
    std::vector<MappingRule> mappings;

    bool operator==(const DeviceProfile&) const = default;
};

struct AppConfig {
    int version{1};
    uint32_t grab_timeout_ms{500};
    bool wayland_only{true};
    std::vector<DeviceProfile> devices;

    bool operator==(const AppConfig&) const = default;
};

/// Parses and validates YAML configuration from a string.
std::expected<AppConfig, std::string> load_config_from_string(std::string_view yaml_text);

/// Loads and validates YAML configuration from disk.
std::expected<AppConfig, std::string> load_config(const std::filesystem::path& path);

/// Serializes AppConfig into canonical YAML.
std::string serialize_config(const AppConfig& cfg);

/// Atomically writes AppConfig to disk using a temporary file, fsync, and rename.
std::expected<void, std::string> save_config_atomic(const std::filesystem::path& path,
                                                    const AppConfig& cfg);

/// Validates an in-memory AppConfig (returns an error string if invalid).
std::expected<void, std::string> validate_config(const AppConfig& cfg);

/// Helper to convert TriggerMode to string ("hold" or "tap").
std::string_view trigger_mode_to_string(TriggerMode mode);

}  // namespace input_remapper
