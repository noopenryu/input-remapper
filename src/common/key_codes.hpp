#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace input_remapper {

/// Resolves a key or mouse button name (including ergonomic aliases like CTRL, SUPER, MOUSE_SIDE)
/// into a Linux EV_KEY event code.
std::optional<uint16_t> key_code_from_name(std::string_view name);

/// Returns the canonical Linux KEY_*/BTN_* name for an EV_KEY code.
std::string key_name_from_code(uint16_t code);

/// Returns true if the code is a standard keyboard modifier (Ctrl, Shift, Alt, Meta).
bool is_modifier_key(uint16_t code);

/// Returns true if the code is a standard mouse button (BTN_LEFT..BTN_TASK).
bool is_mouse_button(uint16_t code);

/// Formats a sequence of key codes as "KEY_A + KEY_B".
std::string format_key_combo(std::span<const uint16_t> codes);

/// Parses a key or combination string ("BTN_SIDE", "CTRL + C", "KEY_LEFTALT, KEY_LEFT").
std::expected<std::vector<uint16_t>, std::string> parse_key_combo_string(std::string_view text);

}  // namespace input_remapper
