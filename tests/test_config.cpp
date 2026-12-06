#include "common/config.hpp"

#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <linux/input-event-codes.h>
#include <unistd.h>

TEST_CASE("load_config_from_string parses valid multi-device YAML", "[config]") {
    const char* yaml = R"(
version: 1
settings:
  grab_timeout_ms: 750
  wayland_only: true
devices:
  - name: "Logitech MX Master"
    vendor_id: 0x046d
    product_id: 0xb034
    enabled: true
    mappings:
      - from: BTN_SIDE
        to: [KEY_LEFTALT, KEY_LEFT]
        mode: tap
        description: "Back"
      - from: BTN_MIDDLE
        to: KEY_LEFTMETA
        mode: hold
  - name: "Keychron"
    mappings:
      - from: "KEY_LEFTALT + KEY_H"
        to: KEY_LEFT
)";

    auto res = umr::load_config_from_string(yaml);
    REQUIRE(res.has_value());
    REQUIRE(res->version == 1);
    REQUIRE(res->grab_timeout_ms == 750);
    REQUIRE(res->wayland_only);
    REQUIRE(res->devices.size() == 2);

    const auto& mouse = res->devices[0];
    REQUIRE(mouse.name == "Logitech MX Master");
    REQUIRE(mouse.vendor_id == 0x046d);
    REQUIRE(mouse.product_id == 0xb034);
    REQUIRE(mouse.mappings.size() == 2);
    REQUIRE(mouse.mappings[0].from == std::vector<uint16_t>{BTN_SIDE});
    REQUIRE(mouse.mappings[0].to == std::vector<uint16_t>{KEY_LEFTALT, KEY_LEFT});
    REQUIRE(mouse.mappings[0].mode == umr::TriggerMode::Tap);
    REQUIRE(mouse.mappings[0].description == "Back");
    REQUIRE(mouse.mappings[1].mode == umr::TriggerMode::Hold);

    const auto& kbd = res->devices[1];
    REQUIRE(kbd.mappings[0].from == std::vector<uint16_t>{KEY_LEFTALT, KEY_H});
    REQUIRE(kbd.mappings[0].to == std::vector<uint16_t>{KEY_LEFT});
}

TEST_CASE("load_config_from_string rejects invalid configs", "[config]") {
    SECTION("unsupported version") {
        auto res = umr::load_config_from_string("version: 99\n");
        REQUIRE_FALSE(res.has_value());
    }

    SECTION("unknown key") {
        auto res = umr::load_config_from_string(R"(
version: 1
devices:
  - name: "Mouse"
    mappings:
      - from: BTN_FAKE_BUTTON
        to: KEY_A
)");
        REQUIRE_FALSE(res.has_value());
    }

    SECTION("duplicate trigger in same device") {
        auto res = umr::load_config_from_string(R"(
version: 1
devices:
  - name: "Mouse"
    mappings:
      - from: [KEY_LEFTALT, KEY_H]
        to: KEY_LEFT
      - from: [KEY_H, KEY_LEFTALT]
        to: KEY_RIGHT
)");
        REQUIRE_FALSE(res.has_value());
    }

    SECTION("invalid mode") {
        auto res = umr::load_config_from_string(R"(
version: 1
devices:
  - name: "Mouse"
    mappings:
      - from: BTN_SIDE
        to: KEY_A
        mode: invalid_mode
)");
        REQUIRE_FALSE(res.has_value());
    }

    SECTION("non-scalar name") {
        auto res = umr::load_config_from_string(R"(
version: 1
devices:
  - name: [a, b]
    mappings:
      - from: BTN_SIDE
        to: KEY_A
)");
        REQUIRE_FALSE(res.has_value());
    }

    SECTION("non-scalar mode") {
        auto res = umr::load_config_from_string(R"(
version: 1
devices:
  - name: "Mouse"
    mappings:
      - from: BTN_SIDE
        to: KEY_A
        mode: [tap]
)");
        REQUIRE_FALSE(res.has_value());
    }

    SECTION("non-scalar description") {
        auto res = umr::load_config_from_string(R"(
version: 1
devices:
  - name: "Mouse"
    mappings:
      - from: BTN_SIDE
        to: KEY_A
        description: {a: 1}
)");
        REQUIRE_FALSE(res.has_value());
    }

    SECTION("null name without vendor or product ID") {
        auto res = umr::load_config_from_string(R"(
version: 1
devices:
  - name: ~
    mappings:
      - from: BTN_SIDE
        to: KEY_A
)");
        REQUIRE_FALSE(res.has_value());
    }
}

TEST_CASE("save_config_atomic and load_config round-trip", "[config]") {
    umr::AppConfig cfg;
    cfg.grab_timeout_ms = 350;
    umr::DeviceProfile dev;
    dev.name = "Test Mouse";
    dev.vendor_id = 0x1234;
    dev.product_id = 0x5678;
    dev.mappings.push_back(umr::MappingRule{
        {BTN_SIDE}, {KEY_LEFTCTRL, KEY_C}, umr::TriggerMode::Tap, "Copy"});
    cfg.devices.push_back(dev);

    auto tmp_dir = std::filesystem::temp_directory_path() /
                   ("umr_test_" + std::to_string(::getpid()));
    auto file_path = tmp_dir / "config.yaml";

    auto saved = umr::save_config_atomic(file_path, cfg);
    REQUIRE(saved.has_value());

    auto reloaded = umr::load_config(file_path);
    REQUIRE(reloaded.has_value());
    REQUIRE(reloaded->grab_timeout_ms == 350);
    REQUIRE(reloaded->devices.size() == 1);
    REQUIRE(reloaded->devices[0].name == "Test Mouse");
    REQUIRE(reloaded->devices[0].vendor_id == 0x1234);
    REQUIRE(reloaded->devices[0].mappings[0].to == std::vector<uint16_t>{KEY_LEFTCTRL, KEY_C});
    REQUIRE(reloaded->devices[0].mappings[0].mode == umr::TriggerMode::Tap);

    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
}
