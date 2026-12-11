#include "common/key_codes.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <libevdev/libevdev.h>
#include <linux/input-event-codes.h>

namespace input_remapper {
namespace {

struct KeyAlias {
    std::string_view alias;
    uint16_t code;
};

constexpr std::array<KeyAlias, 29> kKeyAliases{{
    {"CTRL", KEY_LEFTCTRL},
    {"LCTRL", KEY_LEFTCTRL},
    {"RCTRL", KEY_RIGHTCTRL},
    {"SHIFT", KEY_LEFTSHIFT},
    {"LSHIFT", KEY_LEFTSHIFT},
    {"RSHIFT", KEY_RIGHTSHIFT},
    {"ALT", KEY_LEFTALT},
    {"LALT", KEY_LEFTALT},
    {"RALT", KEY_RIGHTALT},
    {"ALTGR", KEY_RIGHTALT},
    {"SUPER", KEY_LEFTMETA},
    {"META", KEY_LEFTMETA},
    {"WIN", KEY_LEFTMETA},
    {"LSUPER", KEY_LEFTMETA},
    {"RSUPER", KEY_RIGHTMETA},
    {"ESC", KEY_ESC},
    {"ESCAPE", KEY_ESC},
    {"ENTER", KEY_ENTER},
    {"RETURN", KEY_ENTER},
    {"SPACE", KEY_SPACE},
    {"TAB", KEY_TAB},
    {"BACKSPACE", KEY_BACKSPACE},
    {"BS", KEY_BACKSPACE},
    {"CAPSLOCK", KEY_CAPSLOCK},
    {"CAPS", KEY_CAPSLOCK},
    {"MOUSE_LEFT", BTN_LEFT},
    {"MOUSE_RIGHT", BTN_RIGHT},
    {"MOUSE_MIDDLE", BTN_MIDDLE},
    {"MOUSE_SIDE", BTN_SIDE},
}};

constexpr std::array<KeyAlias, 3> kExtraMouseAliases{{
    {"MOUSE_BACK", BTN_SIDE},
    {"MOUSE_EXTRA", BTN_EXTRA},
    {"MOUSE_FORWARD", BTN_EXTRA},
}};

std::string trim_and_upper(std::string_view sv) {
    size_t start = 0;
    while (start < sv.size() && std::isspace(static_cast<unsigned char>(sv[start])) != 0) {
        ++start;
    }
    size_t end = sv.size();
    while (end > start && std::isspace(static_cast<unsigned char>(sv[end - 1])) != 0) {
        --end;
    }
    std::string out;
    out.reserve(end - start);
    for (size_t i = start; i < end; ++i) {
        out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(sv[i]))));
    }
    return out;
}

}  // namespace

std::optional<uint16_t> key_code_from_name(std::string_view name) {
    // Embedded NUL / control bytes must not silently truncate the name at
    // the libevdev C-string boundary (M8).
    for (char ch : name) {
        if (static_cast<unsigned char>(ch) < 0x20 || ch == '\x7f') {
            return std::nullopt;
        }
    }
    std::string upper = trim_and_upper(name);
    if (upper.empty() || upper.find('\0') != std::string::npos) {
        return std::nullopt;
    }

    for (const auto& entry : kKeyAliases) {
        if (entry.alias == upper) {
            return entry.code;
        }
    }
    for (const auto& entry : kExtraMouseAliases) {
        if (entry.alias == upper) {
            return entry.code;
        }
    }

    int code = libevdev_event_code_from_name(EV_KEY, upper.c_str());
    if (code >= 0 && code <= KEY_MAX) {
        return static_cast<uint16_t>(code);
    }

    if (!upper.starts_with("KEY_") && !upper.starts_with("BTN_")) {
        std::string with_key = "KEY_" + upper;
        code = libevdev_event_code_from_name(EV_KEY, with_key.c_str());
        if (code >= 0 && code <= KEY_MAX) {
            return static_cast<uint16_t>(code);
        }

        std::string with_btn = "BTN_" + upper;
        code = libevdev_event_code_from_name(EV_KEY, with_btn.c_str());
        if (code >= 0 && code <= KEY_MAX) {
            return static_cast<uint16_t>(code);
        }
    }

    return std::nullopt;
}

std::string key_name_from_code(uint16_t code) {
    const char* name = libevdev_event_code_get_name(EV_KEY, code);
    if (name != nullptr) {
        return std::string(name);
    }
    return std::format("KEY_UNKNOWN_{}", code);
}

bool is_modifier_key(uint16_t code) {
    switch (code) {
        case KEY_LEFTCTRL:
        case KEY_RIGHTCTRL:
        case KEY_LEFTSHIFT:
        case KEY_RIGHTSHIFT:
        case KEY_LEFTALT:
        case KEY_RIGHTALT:
        case KEY_LEFTMETA:
        case KEY_RIGHTMETA:
            return true;
        default:
            return false;
    }
}

bool is_mouse_button(uint16_t code) {
    return code >= BTN_MOUSE && code <= BTN_TASK;
}

std::string format_key_combo(std::span<const uint16_t> codes) {
    std::string out;
    for (size_t i = 0; i < codes.size(); ++i) {
        if (i > 0) {
            out += " + ";
        }
        out += key_name_from_code(codes[i]);
    }
    return out;
}

std::expected<std::vector<uint16_t>, std::string> parse_key_combo_string(std::string_view text) {
    for (char ch : text) {
        if ((static_cast<unsigned char>(ch) < 0x20 && ch != '\t') || ch == '\x7f' ||
            ch == '\0') {
            return std::unexpected("Control character in key combination string");
        }
    }
    std::vector<uint16_t> result;
    size_t pos = 0;
    while (true) {
        size_t next = text.find_first_of("+,", pos);
        std::string_view token =
            (next == std::string_view::npos) ? text.substr(pos) : text.substr(pos, next - pos);
        std::string normalized = trim_and_upper(token);
        if (normalized.empty()) {
            // Leading/trailing/doubled separators (and empty input) are
            // rejected instead of silently tolerated (M7).
            return std::unexpected("Empty key token in combination string");
        }
        auto code = key_code_from_name(normalized);
        if (!code) {
            return std::unexpected(std::format("Unknown key or button name: '{}'", token));
        }
        if (std::ranges::find(result, *code) != result.end()) {
            return std::unexpected(
                std::format("Duplicate key '{}' in combination string", normalized));
        }
        result.push_back(*code);

        if (next == std::string_view::npos) {
            break;
        }
        pos = next + 1;
        if (pos > text.size()) {
            break;
        }
    }

    if (result.empty()) {
        return std::unexpected("Key combination cannot be empty");
    }
    return result;
}

}  // namespace input_remapper
