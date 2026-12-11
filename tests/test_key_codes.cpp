#include "common/key_codes.hpp"

#include <catch2/catch_test_macros.hpp>
#include <linux/input-event-codes.h>

TEST_CASE("key_code_from_name resolves canonical and aliased names", "[key_codes]") {
    REQUIRE(input_remapper::key_code_from_name("KEY_A") == KEY_A);
    REQUIRE(input_remapper::key_code_from_name("key_esc") == KEY_ESC);
    REQUIRE(input_remapper::key_code_from_name("BTN_SIDE") == BTN_SIDE);
    REQUIRE(input_remapper::key_code_from_name("  ctrl  ") == KEY_LEFTCTRL);
    REQUIRE(input_remapper::key_code_from_name("super") == KEY_LEFTMETA);
    REQUIRE(input_remapper::key_code_from_name("mouse_side") == BTN_SIDE);
    REQUIRE(input_remapper::key_code_from_name("mouse_forward") == BTN_EXTRA);
    REQUIRE(input_remapper::key_code_from_name("c") == KEY_C);
    REQUIRE_FALSE(input_remapper::key_code_from_name("NOT_A_REAL_KEY").has_value());
    REQUIRE_FALSE(input_remapper::key_code_from_name("").has_value());
}

TEST_CASE("parse_key_combo_string and format_key_combo round-trip", "[key_codes]") {
    auto parsed = input_remapper::parse_key_combo_string("ctrl + shift + t");
    REQUIRE(parsed.has_value());
    REQUIRE(parsed->size() == 3);
    REQUIRE((*parsed)[0] == KEY_LEFTCTRL);
    REQUIRE((*parsed)[1] == KEY_LEFTSHIFT);
    REQUIRE((*parsed)[2] == KEY_T);

    REQUIRE(input_remapper::format_key_combo(*parsed) == "KEY_LEFTCTRL + KEY_LEFTSHIFT + KEY_T");
    REQUIRE_FALSE(input_remapper::parse_key_combo_string("KEY_A + BOGUS").has_value());
    REQUIRE_FALSE(input_remapper::parse_key_combo_string("   ").has_value());
}

TEST_CASE("combo parsing is strict about separators and duplicates (review M7/M8)", "[key_codes]") {
    REQUIRE_FALSE(input_remapper::parse_key_combo_string("KEY_A + ").has_value());
    REQUIRE_FALSE(input_remapper::parse_key_combo_string("KEY_A,").has_value());
    REQUIRE_FALSE(input_remapper::parse_key_combo_string("KEY_A + KEY_A").has_value());
    REQUIRE_FALSE(input_remapper::parse_key_combo_string("KEY_A++KEY_B").has_value());
    REQUIRE_FALSE(input_remapper::parse_key_combo_string("+KEY_A").has_value());
    REQUIRE_FALSE(input_remapper::parse_key_combo_string("").has_value());

    // Embedded NUL must not truncate to a valid prefix.
    std::string with_nul("KEY_A");
    with_nul.push_back('\0');
    with_nul += "junk";
    REQUIRE_FALSE(input_remapper::key_code_from_name(with_nul).has_value());
    REQUIRE_FALSE(input_remapper::parse_key_combo_string(with_nul).has_value());
}

TEST_CASE("modifier and mouse button classification", "[key_codes]") {
    REQUIRE(input_remapper::is_modifier_key(KEY_LEFTCTRL));
    REQUIRE(input_remapper::is_modifier_key(KEY_RIGHTALT));
    REQUIRE_FALSE(input_remapper::is_modifier_key(KEY_A));

    REQUIRE(input_remapper::is_mouse_button(BTN_LEFT));
    REQUIRE(input_remapper::is_mouse_button(BTN_SIDE));
    REQUIRE(input_remapper::is_mouse_button(BTN_TASK));
    REQUIRE_FALSE(input_remapper::is_mouse_button(KEY_SPACE));
}
