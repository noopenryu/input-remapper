#include "common/config.hpp"

#include "common/key_codes.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <linux/input-event-codes.h>
#include <set>
#include <sys/stat.h>
#include <unistd.h>
#include <yaml-cpp/yaml.h>

namespace input_remapper {
namespace {

constexpr size_t kMaxConfigBytes = 1u << 20;  // 1 MiB hard cap on config reads
constexpr size_t kMaxDevices = 128;
constexpr size_t kMaxMappingsPerDevice = 512;
constexpr size_t kMaxNameLen = 256;
constexpr size_t kMaxDescriptionLen = 512;
constexpr uint32_t kMaxGrabTimeoutMs = 10000;

std::string to_lower(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char ch : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

std::string trim_copy(std::string_view sv) {
    size_t start = 0;
    while (start < sv.size() && std::isspace(static_cast<unsigned char>(sv[start])) != 0) ++start;
    size_t end = sv.size();
    while (end > start && std::isspace(static_cast<unsigned char>(sv[end - 1])) != 0) --end;
    return std::string(sv.substr(start, end - start));
}

/// Strict UTF-8 validation + rejection of C0/C1 control characters (except
/// tab, which YAML may legitimately embed). Device names come from USB
/// descriptors, so this input is attacker-influenced (M5).
bool is_valid_text(std::string_view sv) {
    size_t i = 0;
    while (i < sv.size()) {
        unsigned char c = static_cast<unsigned char>(sv[i]);
        if (c < 0x80) {
            if ((c < 0x20 && c != '\t') || c == 0x7f) return false;
            ++i;
            continue;
        }
        size_t len = 0;
        uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
        else return false;
        if (i + len > sv.size()) return false;
        for (size_t k = 1; k < len; ++k) {
            unsigned char cc = static_cast<unsigned char>(sv[i + k]);
            if ((cc & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (cc & 0x3F);
        }
        // Overlong forms, surrogates, and out-of-range code points.
        if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) ||
            (len == 4 && cp < 0x10000) || cp > 0x10FFFF ||
            (cp >= 0xD800 && cp <= 0xDFFF)) {
            return false;
        }
        // C1 controls U+0080..U+009F are rejected too.
        if (cp >= 0x80 && cp <= 0x9F) return false;
        i += len;
    }
    return true;
}

bool has_embedded_nul(std::string_view sv) { return sv.find('\0') != std::string_view::npos; }

std::expected<void, std::string> check_keys(const YAML::Node& node,
                                              std::initializer_list<std::string_view> allowed,
                                              std::string_view where) {
    std::set<std::string> seen;
    for (const auto& kv : node) {
        if (!kv.first.IsScalar()) {
            return std::unexpected(std::format("Non-scalar key in {}", where));
        }
        std::string key = kv.first.as<std::string>();
        if (!seen.insert(key).second) {
            return std::unexpected(std::format("Duplicate key '{}' in {}", key, where));
        }
        bool ok = false;
        for (auto a : allowed) ok = ok || (a == key);
        if (!ok) {
            return std::unexpected(std::format("Unknown key '{}' in {}", key, where));
        }
    }
    return {};
}

std::expected<std::vector<uint16_t>, std::string> parse_key_list_node(const YAML::Node& node,
                                                                      std::string_view field_name) {
    if (!node) {
        return std::unexpected(std::format("Missing required field '{}'", field_name));
    }
    if (node.IsNull()) {
        return std::unexpected(std::format("Field '{}' must not be null", field_name));
    }

    if (node.IsScalar()) {
        return parse_key_combo_string(node.as<std::string>());
    }

    if (node.IsSequence()) {
        std::vector<uint16_t> codes;
        for (const auto& item : node) {
            if (!item.IsScalar() || item.IsNull()) {
                return std::unexpected(
                    std::format("Field '{}' elements must be key name strings", field_name));
            }
            // Sequence elements may themselves be combo strings ("CTRL + C").
            auto combo = parse_key_combo_string(item.as<std::string>());
            if (!combo) {
                return std::unexpected(
                    std::format("Invalid key in field '{}': {}", field_name, combo.error()));
            }
            for (uint16_t code : *combo) {
                if (std::ranges::find(codes, code) != codes.end()) {
                    return std::unexpected(std::format(
                        "Duplicate key '{}' in field '{}'", key_name_from_code(code), field_name));
                }
                codes.push_back(code);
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
    if (!node.IsScalar() || node.IsNull()) {
        return std::unexpected(std::format("Field '{}' must be an integer or hex string", field_name));
    }
    std::string raw = trim_copy(node.as<std::string>());
    if (raw.empty() || raw.starts_with('-') || raw.starts_with('+')) {
        return std::unexpected(std::format("Invalid uint16 value '{}' for '{}'", raw, field_name));
    }
    // Decimal unless 0x-prefixed; never octal (010 means ten, not eight) (M6).
    int base = 10;
    std::string_view digits(raw);
    if (raw.starts_with("0x") || raw.starts_with("0X")) {
        base = 16;
        digits.remove_prefix(2);
    }
    if (digits.empty()) {
        return std::unexpected(std::format("Invalid uint16 value '{}' for '{}'", raw, field_name));
    }
    unsigned long val = 0;
    auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), val, base);
    if (ec != std::errc{} || ptr != digits.data() + digits.size() || val > 0xFFFF) {
        return std::unexpected(std::format("Invalid uint16 value '{}' for '{}'", raw, field_name));
    }
    return static_cast<uint16_t>(val);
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

std::expected<std::string, std::string> try_serialize_config(const AppConfig& cfg) {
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

    if (!out.good()) {
        return std::unexpected("YAML emitter failed while serializing config");
    }
    std::string result(out.c_str());
    if (!result.empty() && result.back() != '\n') {
        result.push_back('\n');
    }
    return result;
}

template <typename T>
std::expected<T, std::string> parse_yaml_scalar(const YAML::Node& node, std::string_view field) {
    try {
        return node.as<T>();
    } catch (const YAML::Exception& e) {
        return std::unexpected(std::format("Invalid '{}': {}", field, e.what()));
    }
}

}  // namespace

std::string_view trigger_mode_to_string(TriggerMode mode) {
    return mode == TriggerMode::Tap ? "tap" : "hold";
}

std::expected<void, std::string> validate_config(const AppConfig& cfg) {
    if (cfg.version != 1) {
        return std::unexpected(std::format("Unsupported config version: {} (expected 1)", cfg.version));
    }
    if (cfg.grab_timeout_ms > kMaxGrabTimeoutMs) {
        return std::unexpected(std::format("grab_timeout_ms {} exceeds max {} ms",
                                           cfg.grab_timeout_ms, kMaxGrabTimeoutMs));
    }
    if (cfg.devices.size() > kMaxDevices) {
        return std::unexpected(std::format("Too many device profiles (max {})", kMaxDevices));
    }

    std::set<std::array<std::string, 3>> seen_profiles;
    for (size_t di = 0; di < cfg.devices.size(); ++di) {
        const auto& dev = cfg.devices[di];
        const std::string trimmed_name = trim_copy(dev.name);
        if (trimmed_name.empty() && !dev.vendor_id.has_value() && !dev.product_id.has_value()) {
            return std::unexpected(
                std::format("Device profile #{} must specify at least 'name' or vendor/product IDs", di));
        }
        if (trimmed_name.empty() && !(dev.vendor_id.has_value() && dev.product_id.has_value())) {
            return std::unexpected(std::format(
                "Device profile #{} without a name must specify both vendor_id and product_id", di));
        }
        if (dev.name.size() > kMaxNameLen || !is_valid_text(dev.name)) {
            return std::unexpected(std::format(
                "Device profile #{} has an invalid or over-long name", di));
        }
        if (dev.mappings.size() > kMaxMappingsPerDevice) {
            return std::unexpected(std::format(
                "Device '{}' has too many mappings (max {})", dev.name, kMaxMappingsPerDevice));
        }

        // Duplicate profiles (same identity) shadow each other at match time.
        std::array<std::string, 3> identity{
            to_lower(trim_copy(dev.name)),
            dev.vendor_id ? std::to_string(*dev.vendor_id) : std::string{},
            dev.product_id ? std::to_string(*dev.product_id) : std::string{}};
        if (!seen_profiles.insert(identity).second) {
            return std::unexpected(std::format(
                "Duplicate device profile '{}' (same name/vendor/product IDs)", dev.name));
        }

        std::set<std::vector<uint16_t>> seen_triggers;
        for (size_t mi = 0; mi < dev.mappings.size(); ++mi) {
            const auto& rule = dev.mappings[mi];
            if (rule.mode != TriggerMode::Hold && rule.mode != TriggerMode::Tap) {
                return std::unexpected(std::format(
                    "Device '{}' mapping #{} has an invalid mode", dev.name, mi));
            }
            auto check_codes = [&](const std::vector<uint16_t>& codes, std::string_view field,
                                   size_t max_len) -> std::expected<void, std::string> {
                if (codes.empty()) {
                    return std::unexpected(std::format(
                        "Device '{}' mapping #{} has empty '{}'", dev.name, mi, field));
                }
                if (codes.size() > max_len) {
                    return std::unexpected(std::format(
                        "Device '{}' mapping #{} '{}' exceeds max {} keys",
                        dev.name, mi, field, max_len));
                }
                std::set<uint16_t> seen;
                for (uint16_t c : codes) {
                    if (c > KEY_MAX) {
                        return std::unexpected(std::format(
                            "Device '{}' mapping #{} '{}' has out-of-range key code {} (max {})",
                            dev.name, mi, field, c, KEY_MAX));
                    }
                    if (!seen.insert(c).second) {
                        return std::unexpected(std::format(
                            "Device '{}' mapping #{} '{}' has duplicate key code {}",
                            dev.name, mi, field, c));
                    }
                }
                return {};
            };
            if (auto ok = check_codes(rule.from, "from", 6); !ok) return std::unexpected(ok.error());
            if (auto ok = check_codes(rule.to, "to", 8); !ok) return std::unexpected(ok.error());
            if (rule.description.size() > kMaxDescriptionLen || !is_valid_text(rule.description)) {
                return std::unexpected(std::format(
                    "Device '{}' mapping #{} has an invalid or over-long description",
                    dev.name, mi));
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
    if (trim_copy(yaml_text).empty()) {
        return std::unexpected("Config is empty");
    }
    if (yaml_text.size() > kMaxConfigBytes) {
        return std::unexpected("Config exceeds maximum size");
    }

    std::vector<YAML::Node> docs;
    try {
        docs = YAML::LoadAll(std::string(yaml_text));
    } catch (const YAML::Exception& e) {
        return std::unexpected(std::format("YAML parse error: {}", e.what()));
    }
    if (docs.size() != 1) {
        return std::unexpected(
            std::format("Config must contain exactly one YAML document (got {})", docs.size()));
    }
    const YAML::Node& root = docs[0];

    if (!root || root.IsNull()) {
        return std::unexpected("Config is empty");
    }
    if (!root.IsMap()) {
        return std::unexpected("Root YAML document must be a mapping");
    }
    if (auto ok = check_keys(root, {"version", "settings", "devices"}, "top level"); !ok) {
        return std::unexpected(ok.error());
    }

    AppConfig cfg;
    try {
        if (root["version"]) {
            if (root["version"].IsNull()) {
                return std::unexpected("'version' must not be null");
            }
            auto v = parse_yaml_scalar<int>(root["version"], "version");
            if (!v) return std::unexpected(v.error());
            cfg.version = *v;
        }

        if (const auto settings = root["settings"]; settings) {
            if (settings.IsNull() || !settings.IsMap()) {
                return std::unexpected("'settings' must be a mapping");
            }
            if (auto ok = check_keys(settings, {"grab_timeout_ms", "wayland_only"}, "'settings'"); !ok) {
                return std::unexpected(ok.error());
            }
            if (settings["grab_timeout_ms"]) {
                if (settings["grab_timeout_ms"].IsNull()) {
                    return std::unexpected("'grab_timeout_ms' must not be null");
                }
                auto v = parse_yaml_scalar<int64_t>(settings["grab_timeout_ms"], "grab_timeout_ms");
                if (!v) return std::unexpected(v.error());
                if (*v < 0 || *v > static_cast<int64_t>(kMaxGrabTimeoutMs)) {
                    return std::unexpected(std::format(
                        "Invalid 'grab_timeout_ms': {} (expected 0..{})", *v, kMaxGrabTimeoutMs));
                }
                cfg.grab_timeout_ms = static_cast<uint32_t>(*v);
            }
            if (settings["wayland_only"]) {
                if (settings["wayland_only"].IsNull()) {
                    return std::unexpected("'wayland_only' must not be null");
                }
                auto v = parse_yaml_scalar<bool>(settings["wayland_only"], "wayland_only");
                if (!v) return std::unexpected(v.error());
                cfg.wayland_only = *v;
            }
        }

        if (const auto devices_node = root["devices"]; devices_node) {
            if (devices_node.IsNull() || !devices_node.IsSequence()) {
                return std::unexpected("'devices' must be a sequence");
            }
            for (size_t di = 0; di < devices_node.size(); ++di) {
                const auto& dev_node = devices_node[di];
                if (dev_node.IsNull() || !dev_node.IsMap()) {
                    return std::unexpected(std::format("devices[{}] must be a mapping", di));
                }
                if (auto ok = check_keys(dev_node,
                                         {"name", "vendor_id", "product_id", "enabled", "mappings"},
                                         std::format("devices[{}]", di));
                    !ok) {
                    return std::unexpected(ok.error());
                }
                DeviceProfile profile;
                if (const auto name_node = dev_node["name"]; name_node) {
                    if (name_node.IsNull() || !name_node.IsScalar()) {
                        return std::unexpected(
                            std::format("Field 'name' in devices[{}] must be a non-null string", di));
                    }
                    profile.name = name_node.as<std::string>();
                }
                if (dev_node["vendor_id"]) {
                    auto vid = parse_hex_or_dec_u16(dev_node["vendor_id"], "vendor_id");
                    if (!vid) return std::unexpected(vid.error());
                    profile.vendor_id = *vid;
                }
                if (dev_node["product_id"]) {
                    auto pid = parse_hex_or_dec_u16(dev_node["product_id"], "product_id");
                    if (!pid) return std::unexpected(pid.error());
                    profile.product_id = *pid;
                }
                if (dev_node["enabled"]) {
                    if (dev_node["enabled"].IsNull()) {
                        return std::unexpected(std::format(
                            "Field 'enabled' in device '{}' must not be null", profile.name));
                    }
                    auto v = parse_yaml_scalar<bool>(dev_node["enabled"], "enabled");
                    if (!v) return std::unexpected(v.error());
                    profile.enabled = *v;
                }
                if (const auto mappings_node = dev_node["mappings"]; mappings_node) {
                    if (mappings_node.IsNull() || !mappings_node.IsSequence()) {
                        return std::unexpected(
                            std::format("'mappings' in device '{}' must be a sequence", profile.name));
                    }
                    for (size_t mi = 0; mi < mappings_node.size(); ++mi) {
                        const auto& map_node = mappings_node[mi];
                        if (map_node.IsNull() || !map_node.IsMap()) {
                            return std::unexpected(std::format(
                                "Mapping #{} in device '{}' must be a mapping", mi, profile.name));
                        }
                        if (auto ok = check_keys(map_node, {"from", "to", "mode", "description"},
                                                 std::format("mapping #{} in device '{}'", mi,
                                                             profile.name));
                            !ok) {
                            return std::unexpected(ok.error());
                        }
                        MappingRule rule;
                        auto from = parse_key_list_node(map_node["from"], "from");
                        if (!from) return std::unexpected(from.error());
                        rule.from = std::move(*from);

                        auto to = parse_key_list_node(map_node["to"], "to");
                        if (!to) return std::unexpected(to.error());
                        rule.to = std::move(*to);

                        if (const auto mode_node = map_node["mode"]; mode_node) {
                            if (mode_node.IsNull() || !mode_node.IsScalar()) {
                                return std::unexpected(std::format(
                                    "Field 'mode' in device '{}' must be a non-null string",
                                    profile.name));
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

                        if (const auto desc_node = map_node["description"]; desc_node) {
                            if (desc_node.IsNull() || !desc_node.IsScalar()) {
                                return std::unexpected(std::format(
                                    "Field 'description' in device '{}' must be a non-null string",
                                    profile.name));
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
    std::string path_str = path.string();
    if (has_embedded_nul(path_str)) {
        return std::unexpected("Config path contains an embedded NUL byte");
    }

    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        int saved = errno;
        return std::unexpected(
            std::format("Failed to open config file '{}': {}", path_str, std::strerror(saved)));
    }

    struct stat st {};
    if (::fstat(fd, &st) != 0) {
        int saved = errno;
        ::close(fd);
        return std::unexpected(
            std::format("Failed to stat config file '{}': {}", path_str, std::strerror(saved)));
    }
    if (!S_ISREG(st.st_mode)) {
        ::close(fd);
        return std::unexpected(
            std::format("Config path '{}' is not a regular file", path_str));
    }
    if (st.st_size < 0 || static_cast<size_t>(st.st_size) > kMaxConfigBytes) {
        ::close(fd);
        return std::unexpected(std::format(
            "Config file '{}' exceeds maximum size of {} bytes", path_str, kMaxConfigBytes));
    }

    std::string content;
    content.reserve(static_cast<size_t>(std::max<int64_t>(st.st_size, 0)));
    std::array<char, 8192> buf{};
    while (true) {
        ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n > 0) {
            if (content.size() + static_cast<size_t>(n) > kMaxConfigBytes) {
                ::close(fd);
                return std::unexpected(std::format(
                    "Config file '{}' exceeds maximum size of {} bytes", path_str, kMaxConfigBytes));
            }
            content.append(buf.data(), static_cast<size_t>(n));
            continue;
        }
        if (n == 0) break;
        if (errno == EINTR) continue;
        int saved = errno;
        ::close(fd);
        return std::unexpected(
            std::format("Failed to read config file '{}': {}", path_str, std::strerror(saved)));
    }
    ::close(fd);

    auto parsed = load_config_from_string(content);
    if (!parsed) {
        return std::unexpected(std::format("Invalid config '{}': {}", path_str, parsed.error()));
    }
    return parsed;
}

std::string serialize_config(const AppConfig& cfg) {
    auto result = try_serialize_config(cfg);
    return result ? std::move(*result) : std::string{};
}

std::expected<void, std::string> save_config_atomic(const std::filesystem::path& path,
                                                    const AppConfig& cfg) {
    if (auto valid = validate_config(cfg); !valid) {
        return std::unexpected(valid.error());
    }
    if (has_embedded_nul(path.string())) {
        return std::unexpected("Config path contains an embedded NUL byte");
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

    auto content_res = try_serialize_config(cfg);
    if (!content_res) {
        return std::unexpected(content_res.error());
    }
    const std::string& content = *content_res;

    // Preserve the existing file's rw permission bits; default to 0644 for a new file.
    mode_t target_mode = 0644;
    struct stat st {};
    if (::stat(path.c_str(), &st) == 0) {
        target_mode = st.st_mode & 0666;
    }

    // mkostemp: unpredictable name, O_EXCL | O_CLOEXEC creation — a planted symlink at a
    // guessed temp path can never redirect the write (H5).
    std::string tmp_template = path.string() + ".tmp.XXXXXX";
    std::vector<char> tmp_buf(tmp_template.begin(), tmp_template.end());
    tmp_buf.push_back('\0');
    int fd = ::mkostemp(tmp_buf.data(), O_CLOEXEC);
    if (fd < 0) {
        return std::unexpected(
            std::format("Failed to create temp file for '{}': {}", path.string(),
                        std::strerror(errno)));
    }
    std::string tmp_path(tmp_buf.data());
    auto cleanup_tmp = [&]() {
        ::close(fd);
        std::error_code rec;
        std::filesystem::remove(tmp_path, rec);
    };

    if (::fchmod(fd, target_mode) != 0) {
        int saved = errno;
        cleanup_tmp();
        return std::unexpected(std::format("Failed to chmod temp file '{}': {}",
                                           tmp_path, std::strerror(saved)));
    }

    size_t written = 0;
    while (written < content.size()) {
        ssize_t n = ::write(fd, content.data() + written, content.size() - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            int saved = errno;
            cleanup_tmp();
            return std::unexpected(
                std::format("Failed writing '{}': {}", tmp_path, std::strerror(saved)));
        }
        written += static_cast<size_t>(n);
    }

    if (::fsync(fd) != 0) {
        int saved = errno;
        cleanup_tmp();
        return std::unexpected(
            std::format("Failed fsync on '{}': {}", tmp_path, std::strerror(saved)));
    }
    if (::close(fd) != 0) {
        int saved = errno;
        std::error_code rec;
        std::filesystem::remove(tmp_path, rec);
        return std::unexpected(
            std::format("Failed to close '{}': {}", tmp_path, std::strerror(saved)));
    }

    std::filesystem::rename(tmp_path, path, ec);
    if (ec) {
        std::error_code rec;
        std::filesystem::remove(tmp_path, rec);
        return std::unexpected(std::format("Failed to rename '{}' -> '{}': {}",
                                           tmp_path, path.string(), ec.message()));
    }

    // fsync the parent directory so the rename itself is durable.
    std::string dir_str = parent.empty() ? "." : parent.string();
    int dfd = ::open(dir_str.c_str(), O_RDONLY | O_CLOEXEC);
    if (dfd >= 0) {
        ::fsync(dfd);
        ::close(dfd);
    }
    return {};
}

}  // namespace input_remapper
