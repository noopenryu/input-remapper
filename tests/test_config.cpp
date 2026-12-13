#include "common/config.hpp"

#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <fstream>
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

    auto res = input_remapper::load_config_from_string(yaml);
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
    REQUIRE(mouse.mappings[0].mode == input_remapper::TriggerMode::Tap);
    REQUIRE(mouse.mappings[0].description == "Back");
    REQUIRE(mouse.mappings[1].mode == input_remapper::TriggerMode::Hold);

    const auto& kbd = res->devices[1];
    REQUIRE(kbd.mappings[0].from == std::vector<uint16_t>{KEY_LEFTALT, KEY_H});
    REQUIRE(kbd.mappings[0].to == std::vector<uint16_t>{KEY_LEFT});
}

TEST_CASE("load_config_from_string rejects invalid configs", "[config]") {
    SECTION("unsupported version") {
        auto res = input_remapper::load_config_from_string("version: 99\n");
        REQUIRE_FALSE(res.has_value());
    }

    SECTION("unknown key") {
        auto res = input_remapper::load_config_from_string(R"(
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
        auto res = input_remapper::load_config_from_string(R"(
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
        auto res = input_remapper::load_config_from_string(R"(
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
        auto res = input_remapper::load_config_from_string(R"(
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
        auto res = input_remapper::load_config_from_string(R"(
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
        auto res = input_remapper::load_config_from_string(R"(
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
        auto res = input_remapper::load_config_from_string(R"(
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
    input_remapper::AppConfig cfg;
    cfg.grab_timeout_ms = 350;
    input_remapper::DeviceProfile dev;
    dev.name = "Test Mouse";
    dev.vendor_id = 0x1234;
    dev.product_id = 0x5678;
    dev.mappings.push_back(input_remapper::MappingRule{
        {BTN_SIDE}, {KEY_LEFTCTRL, KEY_C}, input_remapper::TriggerMode::Tap, "Copy"});
    cfg.devices.push_back(dev);

    auto tmp_dir = std::filesystem::temp_directory_path() /
                   ("input_remapper_test_" + std::to_string(::getpid()));
    auto file_path = tmp_dir / "config.yaml";

    auto saved = input_remapper::save_config_atomic(file_path, cfg);
    REQUIRE(saved.has_value());

    auto reloaded = input_remapper::load_config(file_path);
    REQUIRE(reloaded.has_value());
    REQUIRE(reloaded->grab_timeout_ms == 350);
    REQUIRE(reloaded->devices.size() == 1);
    REQUIRE(reloaded->devices[0].name == "Test Mouse");
    REQUIRE(reloaded->devices[0].vendor_id == 0x1234);
    REQUIRE(reloaded->devices[0].mappings[0].to == std::vector<uint16_t>{KEY_LEFTCTRL, KEY_C});
    REQUIRE(reloaded->devices[0].mappings[0].mode == input_remapper::TriggerMode::Tap);

    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
}

TEST_CASE("load_config rejects non-regular, empty, and oversized inputs (H2/M1)", "[config]") {
    auto tmp_dir = std::filesystem::temp_directory_path() /
                   ("input_remapper_test_load_" + std::to_string(::getpid()));
    std::filesystem::create_directories(tmp_dir);

    // Directory reads as the (previously silently valid) default config.
    REQUIRE_FALSE(input_remapper::load_config(tmp_dir).has_value());
    // /dev/zero never EOFs; must be rejected as non-regular immediately.
    REQUIRE_FALSE(input_remapper::load_config("/dev/zero").has_value());

    auto empty_path = tmp_dir / "empty.yaml";
    {
        std::ofstream f(empty_path);
    }
    REQUIRE_FALSE(input_remapper::load_config(empty_path).has_value());
    REQUIRE_FALSE(input_remapper::load_config_from_string("").has_value());
    REQUIRE_FALSE(input_remapper::load_config_from_string("# only a comment\n").has_value());

    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
}

TEST_CASE("strict schema: unknown/duplicate keys, second doc, nulls (M2/M14)", "[config]") {
    SECTION("unknown top-level key") {
        REQUIRE_FALSE(input_remapper::load_config_from_string("version: 1\nbogus: 2\n").has_value());
    }
    SECTION("unknown settings/device/mapping keys") {
        REQUIRE_FALSE(input_remapper::load_config_from_string(
            "version: 1\nsettings:\n  bogus: 1\n").has_value());
        REQUIRE_FALSE(input_remapper::load_config_from_string(
            "version: 1\ndevices:\n  - name: Mouse\n    bogus: 1\n").has_value());
        REQUIRE_FALSE(input_remapper::load_config_from_string(
            "version: 1\ndevices:\n  - name: Mouse\n    mappings:\n      - from: BTN_SIDE\n        to: KEY_A\n        bogus: 1\n").has_value());
    }
    SECTION("duplicate keys") {
        REQUIRE_FALSE(input_remapper::load_config_from_string("version: 1\nversion: 1\n").has_value());
    }
    SECTION("second document") {
        REQUIRE_FALSE(input_remapper::load_config_from_string("version: 1\n---\nversion: 1\n").has_value());
    }
    SECTION("null fields rejected uniformly") {
        REQUIRE_FALSE(input_remapper::load_config_from_string("version: ~\n").has_value());
        REQUIRE_FALSE(input_remapper::load_config_from_string(
            "version: 1\nsettings:\n  grab_timeout_ms: ~\n").has_value());
        REQUIRE_FALSE(input_remapper::load_config_from_string(
            "version: 1\ndevices:\n  - name: Mouse\n    vendor_id: ~\n").has_value());
        REQUIRE_FALSE(input_remapper::load_config_from_string(
            "version: 1\ndevices:\n  - name: Mouse\n    enabled: ~\n").has_value());
        REQUIRE_FALSE(input_remapper::load_config_from_string(
            "version: 1\ndevices:\n  - name: Mouse\n    mappings:\n      - from: BTN_SIDE\n        to: KEY_A\n        mode: ~\n").has_value());
    }
    SECTION("octal-looking vendor id is decimal (M6)") {
        auto res = input_remapper::load_config_from_string(
            "version: 1\ndevices:\n  - vendor_id: 010\n    product_id: 08\n    mappings:\n      - from: BTN_SIDE\n        to: KEY_A\n");
        REQUIRE(res.has_value());
        REQUIRE(res->devices[0].vendor_id == 10);
        REQUIRE(res->devices[0].product_id == 8);
    }
    SECTION("sequence elements accept combo strings; duplicates reject (M7)") {
        auto ok = input_remapper::load_config_from_string(
            "version: 1\ndevices:\n  - name: Mouse\n    mappings:\n      - from: BTN_SIDE\n        to: [\"CTRL + C\"]\n");
        REQUIRE(ok.has_value());
        REQUIRE(ok->devices[0].mappings[0].to == std::vector<uint16_t>{KEY_LEFTCTRL, KEY_C});
        REQUIRE_FALSE(input_remapper::load_config_from_string(
            "version: 1\ndevices:\n  - name: Mouse\n    mappings:\n      - from: BTN_SIDE\n        to: \"KEY_A + \"\n").has_value());
        REQUIRE_FALSE(input_remapper::load_config_from_string(
            "version: 1\ndevices:\n  - name: Mouse\n    mappings:\n      - from: BTN_SIDE\n        to: \"KEY_A + KEY_A\"\n").has_value());
    }
}

TEST_CASE("validate_config range/code/profile checks (M3/M4/H6)", "[config]") {
    input_remapper::AppConfig base;
    input_remapper::DeviceProfile dev;
    dev.name = "Mouse";

    SECTION("grab timeout bound mirrors the TUI cap") {
        base.grab_timeout_ms = 4000000000u;
        REQUIRE_FALSE(input_remapper::validate_config(base).has_value());
        base.grab_timeout_ms = 10000;
        REQUIRE(input_remapper::validate_config(base).has_value());
    }
    SECTION("out-of-range and duplicate codes") {
        dev.mappings.push_back(input_remapper::MappingRule{{BTN_SIDE}, {0xFFFF}, input_remapper::TriggerMode::Hold, ""});
        base.devices = {dev};
        REQUIRE_FALSE(input_remapper::validate_config(base).has_value());
        dev.mappings[0].to = {KEY_B, KEY_B};
        base.devices = {dev};
        REQUIRE_FALSE(input_remapper::validate_config(base).has_value());
    }
    SECTION("invalid mode enum") {
        dev.mappings.push_back(input_remapper::MappingRule{{BTN_SIDE}, {KEY_A}, static_cast<input_remapper::TriggerMode>(99), ""});
        base.devices = {dev};
        REQUIRE_FALSE(input_remapper::validate_config(base).has_value());
    }
    SECTION("duplicate profiles") {
        base.devices = {dev, dev};
        REQUIRE_FALSE(input_remapper::validate_config(base).has_value());
    }
    SECTION("single-id or whitespace-only-name profile without both IDs rejected") {
        input_remapper::DeviceProfile p;
        p.product_id = 0x0001;
        p.mappings.push_back(input_remapper::MappingRule{{BTN_SIDE}, {KEY_A}, input_remapper::TriggerMode::Hold, ""});
        base.devices = {p};
        REQUIRE_FALSE(input_remapper::validate_config(base).has_value());

        p.name = "   ";
        base.devices = {p};
        REQUIRE_FALSE(input_remapper::validate_config(base).has_value());

        p.vendor_id = 0x046d;
        base.devices = {p};
        REQUIRE(input_remapper::validate_config(base).has_value());
    }
    SECTION("control/invalid-UTF8 description rejected") {
        std::string bad = "ok";
        bad.push_back(static_cast<char>(0xFF));
        bad.push_back(static_cast<char>(0x01));
        dev.mappings.push_back(input_remapper::MappingRule{{BTN_SIDE}, {KEY_A}, input_remapper::TriggerMode::Hold, bad});
        dev.name = "Mouse";
        base.devices = {dev};
        REQUIRE_FALSE(input_remapper::validate_config(base).has_value());
    }
}

TEST_CASE("save_config_atomic ignores planted tmp symlink and preserves mode (H5)", "[config]") {
    auto tmp_dir = std::filesystem::temp_directory_path() /
                   ("input_remapper_test_save_" + std::to_string(::getpid()));
    std::filesystem::create_directories(tmp_dir);
    auto victim = tmp_dir / "victim.txt";
    {
        std::ofstream f(victim);
        f << "precious";
    }
    // Plant a symlink at the old predictable temp path for this pid.
    auto link_path = tmp_dir / ("config.yaml.tmp." + std::to_string(::getpid()));
    std::filesystem::create_symlink(victim, link_path);

    input_remapper::AppConfig cfg;
    input_remapper::DeviceProfile dev;
    dev.name = "Mouse";
    dev.mappings.push_back(input_remapper::MappingRule{{BTN_SIDE}, {KEY_A}, input_remapper::TriggerMode::Hold, ""});
    cfg.devices.push_back(dev);
    auto cfg_path = tmp_dir / "config.yaml";
    auto saved = input_remapper::save_config_atomic(cfg_path, cfg);
    REQUIRE(saved.has_value());

    std::ifstream vf(victim);
    std::string content((std::istreambuf_iterator<char>(vf)), std::istreambuf_iterator<char>());
    REQUIRE(content == "precious");
    REQUIRE(std::filesystem::exists(cfg_path));
    REQUIRE(std::filesystem::is_symlink(link_path));  // link itself untouched

    // Mode preservation: tightened existing file keeps its mode after save,
    // and exec/special bits are stripped (L1).
    std::filesystem::permissions(cfg_path, std::filesystem::perms::owner_all |
                                                std::filesystem::perms::group_read |
                                                std::filesystem::perms::group_exec);
    REQUIRE(input_remapper::save_config_atomic(cfg_path, cfg).has_value());
    auto stripped_mode = std::filesystem::status(cfg_path).permissions();
    REQUIRE((stripped_mode & std::filesystem::perms::owner_exec) == std::filesystem::perms::none);
    REQUIRE((stripped_mode & std::filesystem::perms::group_exec) == std::filesystem::perms::none);
    REQUIRE((stripped_mode & std::filesystem::perms::owner_read) != std::filesystem::perms::none);
    REQUIRE((stripped_mode & std::filesystem::perms::owner_write) != std::filesystem::perms::none);

    std::filesystem::permissions(cfg_path, std::filesystem::perms::owner_read |
                                                std::filesystem::perms::owner_write);
    REQUIRE(input_remapper::save_config_atomic(cfg_path, cfg).has_value());
    auto mode = std::filesystem::status(cfg_path).permissions();
    REQUIRE((mode & std::filesystem::perms::group_all) == std::filesystem::perms::none);
    REQUIRE((mode & std::filesystem::perms::others_all) == std::filesystem::perms::none);

    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
}
