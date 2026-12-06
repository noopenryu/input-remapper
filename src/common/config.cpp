#include "common/config.hpp"

#include "common/key_codes.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <fstream>
#include <set>
#include <sstream>
#include <unistd.h>
#include <yaml-cpp/yaml.h>

namespace umr {
namespace {

std::string to_lower(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char ch : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

std::expected<std::vector<uint16_t>, std::string> parse_key_list_node(const YAML::Node& node,
                                                                      std::string_view field_name) {
    if (!node || node.IsNull()) {
        return std::unexpected(std::format("Missing required field '{}'", field_name));
    }

    if (node.IsScalar()) {
        return parse_key_combo_string(node.as<std::string>());
    }

    if (node.IsSequence()) {
        std::vector<uint16_t> codes;
        for (const auto& item : node) {
            if (!item.IsScalar()) {
                return std::unexpected(
                    std::format("Field '{}' elements must be key name strings", field_name));
            }
            auto raw = item.as<std::string>();
            auto code = key_code_from_name(raw);
            if (!code) {
                return std::unexpected(
                    std::format("Unknown key '{}' in field '{}'", raw, field_name));
            }
            if (std::ranges::find(codes, *code) == codes.end()) {
                codes.push_back(*code);
            }
        }
        if (codes.empty()) {
            return std::unexpected(std::format("Field '{}' cannot be empty", field_name));
        }
        return codes;
    }

    return std::unexpected(
        std::format("Field '{}' must be a key string or a sequence of key strings", field_name));
}

std::expected<uint16_t, std::string> parse_hex_or_dec_u16(const YAML::Node& node,
                                                          std::string_view field_name) {
    if (!node.IsScalar()) {
        return std::unexpected(std::format("Field '{}' must be an integer or hex string", field_name));
    }
    try {
        std::string raw = node.as<std::string>();
        size_t idx = 0;
        unsigned long val = std::stoul(raw, &idx, 0);
        if (idx != raw.size() || val > 0xFFFF) {
            return std::unexpected(std::format("Invalid uint16 value '{}' for '{}'", raw, field_name));
        }
        return static_cast<uint16_t>(val);
    } catch (const std::exception& e) {
        return std::unexpected(std::format("Invalid value for '{}': {}", field_name, e.what()));
    }
}

void emit_key_list(YAML::Emitter& out, const std::vector<uint16_t>& codes) {
    if (codes.size() == 1) {
        out << key_name_from_code(codes[0]);
        return;
    }
    out << YAML::Flow << YAML::BeginSeq;
    for (uint16_t code : codes) {
        out << key_name_from_code(code);
    }
    out << YAML::EndSeq;
}

}  // namespace

std::string_view trigger_mode_to_string(TriggerMode mode) {
    return mode == TriggerMode::Tap ? "tap" : "hold";
}

std::expected<void, std::string> validate_config(const AppConfig& cfg) {
    if (cfg.version != 1) {
        return std::unexpected(std::format("Unsupported config version: {} (expected 1)", cfg.version));
    }

    for (size_t di = 0; di < cfg.devices.size(); ++di) {
        const auto& dev = cfg.devices[di];
        if (dev.name.empty() && !dev.vendor_id.has_value() && !dev.product_id.has_value()) {
            return std::unexpected(
                std::format("Device profile #{} must specify at least 'name' or vendor/product IDs", di));
        }

        std::set<std::vector<uint16_t>> seen_triggers;
        for (size_t mi = 0; mi < dev.mappings.size(); ++mi) {
            const auto& rule = dev.mappings[mi];
            if (rule.from.empty()) {
                return std::unexpected(
                    std::format("Device '{}' mapping #{} has empty 'from'", dev.name, mi));
            }
            if (rule.to.empty()) {
                return std::unexpected(
                    std::format("Device '{}' mapping #{} has empty 'to'", dev.name, mi));
            }
            if (rule.to.size() > 8) {
                return std::unexpected(
                    std::format("Device '{}' mapping #{} 'to' exceeds max 8 keys", dev.name, mi));
            }
            if (rule.from.size() > 6) {
                return std::unexpected(
                    std::format("Device '{}' mapping #{} 'from' exceeds max 6 keys", dev.name, mi));
            }

            std::vector<uint16_t> canonical_from = rule.from;
            std::ranges::sort(canonical_from);
            if (!seen_triggers.insert(canonical_from).second) {
                return std::unexpected(std::format(
                    "Device '{}' has duplicate trigger '{}' in mapping #{}",
                    dev.name, format_key_combo(rule.from), mi));
            }
        }
    }

    return {};
}

std::expected<AppConfig, std::string> load_config_from_string(std::string_view yaml_text) {
    YAML::Node root;
    try {
        root = YAML::Load(std::string(yaml_text));
    } catch (const YAML::Exception& e) {
        return std::unexpected(std::format("YAML parse error: {}", e.what()));
    }

    if (!root || root.IsNull()) {
        return AppConfig{};
    }
    if (!root.IsMap()) {
        return std::unexpected("Root YAML document must be a mapping");
    }

    AppConfig cfg;
    try {
        if (root["version"]) {
            try {
                cfg.version = root["version"].as<int>();
            } catch (const YAML::Exception& e) {
                return std::unexpected(std::format("Invalid 'version': {}", e.what()));
            }
        }

        if (const auto settings = root["settings"]; settings) {
            if (!settings.IsMap()) {
                return std::unexpected("'settings' must be a mapping");
            }
            if (settings["grab_timeout_ms"]) {
                try {
                    cfg.grab_timeout_ms = settings["grab_timeout_ms"].as<uint32_t>();
                } catch (const YAML::Exception& e) {
                    return std::unexpected(std::format("Invalid 'grab_timeout_ms': {}", e.what()));
                }
            }
            if (settings["wayland_only"]) {
                try {
                    cfg.wayland_only = settings["wayland_only"].as<bool>();
                } catch (const YAML::Exception& e) {
                    return std::unexpected(std::format("Invalid 'wayland_only': {}", e.what()));
                }
            }
        }

        if (const auto devices_node = root["devices"]; devices_node) {
            if (!devices_node.IsSequence()) {
                return std::unexpected("'devices' must be a sequence");
            }
            for (size_t di = 0; di < devices_node.size(); ++di) {
                const auto& dev_node = devices_node[di];
                if (!dev_node.IsMap()) {
                    return std::unexpected(std::format("devices[{}] must be a mapping", di));
                }
                DeviceProfile profile;
                if (const auto name_node = dev_node["name"]; name_node && !name_node.IsNull()) {
                    if (!name_node.IsScalar()) {
                        return std::unexpected(
                            std::format("Field 'name' in devices[{}] must be a string", di));
                    }
                    profile.name = name_node.as<std::string>();
                }
                if (dev_node["vendor_id"]) {
                    auto vid = parse_hex_or_dec_u16(dev_node["vendor_id"], "vendor_id");
                    if (!vid) {
                        return std::unexpected(vid.error());
                    }
                    profile.vendor_id = *vid;
                }
                if (dev_node["product_id"]) {
                    auto pid = parse_hex_or_dec_u16(dev_node["product_id"], "product_id");
                    if (!pid) {
                        return std::unexpected(pid.error());
                    }
                    profile.product_id = *pid;
                }
                if (dev_node["enabled"]) {
                    try {
                        profile.enabled = dev_node["enabled"].as<bool>();
                    } catch (const YAML::Exception& e) {
                        return std::unexpected(
                            std::format("Invalid 'enabled' in device '{}': {}", profile.name, e.what()));
                    }
                }
                if (const auto mappings_node = dev_node["mappings"]; mappings_node) {
                    if (!mappings_node.IsSequence()) {
                        return std::unexpected(
                            std::format("'mappings' in device '{}' must be a sequence", profile.name));
                    }
                    for (size_t mi = 0; mi < mappings_node.size(); ++mi) {
                        const auto& map_node = mappings_node[mi];
                        if (!map_node.IsMap()) {
                            return std::unexpected(
                                std::format("Mapping #{} in device '{}' must be a mapping", mi, profile.name));
                        }
                        MappingRule rule;
                        auto from = parse_key_list_node(map_node["from"], "from");
                        if (!from) {
                            return std::unexpected(from.error());
                        }
                        rule.from = std::move(*from);

                        auto to = parse_key_list_node(map_node["to"], "to");
                        if (!to) {
                            return std::unexpected(to.error());
                        }
                        rule.to = std::move(*to);

                        if (const auto mode_node = map_node["mode"]; mode_node && !mode_node.IsNull()) {
                            if (!mode_node.IsScalar()) {
                                return std::unexpected(
                                    std::format("Field 'mode' in device '{}' must be a string", profile.name));
                            }
                            auto mode_str = to_lower(mode_node.as<std::string>());
                            if (mode_str == "hold") {
                                rule.mode = TriggerMode::Hold;
                            } else if (mode_str == "tap") {
                                rule.mode = TriggerMode::Tap;
                            } else {
                                return std::unexpected(std::format(
                                    "Invalid mode '{}' in device '{}' (expected 'hold' or 'tap')",
                                    mode_str, profile.name));
                            }
                        }

                        if (const auto desc_node = map_node["description"]; desc_node && !desc_node.IsNull()) {
                            if (!desc_node.IsScalar()) {
                                return std::unexpected(std::format(
                                    "Field 'description' in device '{}' must be a string", profile.name));
                            }
                            rule.description = desc_node.as<std::string>();
                        }
                        profile.mappings.push_back(std::move(rule));
                    }
                }
                cfg.devices.push_back(std::move(profile));
            }
        }
    } catch (const YAML::Exception& e) {
        return std::unexpected(std::format("YAML error: {}", e.what()));
    }

    if (auto valid = validate_config(cfg); !valid) {
        return std::unexpected(valid.error());
    }
    return cfg;
}

std::expected<AppConfig, std::string> load_config(const std::filesystem::path& path) {
    std::ifstream ifs(path);
    if (!ifs.is_open()) {
        return std::unexpected(
            std::format("Failed to open config file '{}': {}", path.string(), std::strerror(errno)));
    }
    std::ostringstream ss;
    ss << ifs.rdbuf();
    return load_config_from_string(ss.str());
}

std::string serialize_config(const AppConfig& cfg) {
    YAML::Emitter out;
    out << YAML::BeginMap;

    out << YAML::Key << "version" << YAML::Value << cfg.version;

    out << YAML::Key << "settings" << YAML::Value << YAML::BeginMap;
    out << YAML::Key << "grab_timeout_ms" << YAML::Value << cfg.grab_timeout_ms;
    out << YAML::Key << "wayland_only" << YAML::Value << cfg.wayland_only;
    out << YAML::EndMap;

    out << YAML::Key << "devices" << YAML::Value << YAML::BeginSeq;
    for (const auto& dev : cfg.devices) {
        out << YAML::BeginMap;
        out << YAML::Key << "name" << YAML::Value << dev.name;
        if (dev.vendor_id.has_value()) {
            out << YAML::Key << "vendor_id" << YAML::Value << std::format("0x{:04x}", *dev.vendor_id);
        }
        if (dev.product_id.has_value()) {
            out << YAML::Key << "product_id" << YAML::Value << std::format("0x{:04x}", *dev.product_id);
        }
        out << YAML::Key << "enabled" << YAML::Value << dev.enabled;

        out << YAML::Key << "mappings" << YAML::Value << YAML::BeginSeq;
        for (const auto& rule : dev.mappings) {
            out << YAML::BeginMap;
            out << YAML::Key << "from" << YAML::Value;
            emit_key_list(out, rule.from);
            out << YAML::Key << "to" << YAML::Value;
            emit_key_list(out, rule.to);
            out << YAML::Key << "mode" << YAML::Value << std::string(trigger_mode_to_string(rule.mode));
            if (!rule.description.empty()) {
                out << YAML::Key << "description" << YAML::Value << rule.description;
            }
            out << YAML::EndMap;
        }
        out << YAML::EndSeq;
        out << YAML::EndMap;
    }
    out << YAML::EndSeq;
    out << YAML::EndMap;

    std::string result(out.c_str());
    if (!result.empty() && result.back() != '\n') {
        result.push_back('\n');
    }
    return result;
}

std::expected<void, std::string> save_config_atomic(const std::filesystem::path& path,
                                                    const AppConfig& cfg) {
    if (auto valid = validate_config(cfg); !valid) {
        return std::unexpected(valid.error());
    }

    std::error_code ec;
    auto parent = path.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            return std::unexpected(
                std::format("Failed to create directory '{}': {}", parent.string(), ec.message()));
        }
    }

    std::string content = serialize_config(cfg);
    auto tmp_path = path;
    tmp_path += std::format(".tmp.{}", ::getpid());

    int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        return std::unexpected(
            std::format("Failed to create temp file '{}': {}", tmp_path.string(), std::strerror(errno)));
    }

    size_t written = 0;
    while (written < content.size()) {
        ssize_t n = ::write(fd, content.data() + written, content.size() - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            int saved = errno;
            ::close(fd);
            std::filesystem::remove(tmp_path, ec);
            return std::unexpected(
                std::format("Failed writing '{}': {}", tmp_path.string(), std::strerror(saved)));
        }
        written += static_cast<size_t>(n);
    }

    if (::fsync(fd) != 0) {
        int saved = errno;
        ::close(fd);
        std::filesystem::remove(tmp_path, ec);
        return std::unexpected(
            std::format("Failed fsync on '{}': {}", tmp_path.string(), std::strerror(saved)));
    }
    ::close(fd);

    std::filesystem::rename(tmp_path, path, ec);
    if (ec) {
        std::filesystem::remove(tmp_path, ec);
        return std::unexpected(
            std::format("Failed to rename '{}' -> '{}': {}", tmp_path.string(), path.string(), ec.message()));
    }
    return {};
}

}  // namespace umr
