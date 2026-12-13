#include "common/key_codes.hpp"
#include "tui/tui_model.hpp"

#include <catch2/catch_test_macros.hpp>
#include <linux/input-event-codes.h>

namespace {

input_remapper::AppConfig make_sample_config() {
    input_remapper::AppConfig cfg;
    cfg.grab_timeout_ms = 500;
    cfg.wayland_only = true;

    input_remapper::DeviceProfile mouse;
    mouse.name = "Logitech MX Master";
    mouse.vendor_id = 0x046d;
    mouse.product_id = 0xb034;
    mouse.enabled = true;
    mouse.mappings.push_back(input_remapper::MappingRule{
        .from = {BTN_SIDE},
        .to = {KEY_LEFTALT, KEY_LEFT},
        .mode = input_remapper::TriggerMode::Tap,
        .description = "Browser Back",
    });
    mouse.mappings.push_back(input_remapper::MappingRule{
        .from = {BTN_MIDDLE},
        .to = {KEY_LEFTMETA},
        .mode = input_remapper::TriggerMode::Hold,
        .description = "GNOME Overview",
    });

    input_remapper::DeviceProfile kbd;
    kbd.name = "Keychron";
    kbd.enabled = false;
    kbd.mappings.push_back(input_remapper::MappingRule{
        .from = {KEY_CAPSLOCK},
        .to = {KEY_ESC},
        .mode = input_remapper::TriggerMode::Hold,
        .description = "Caps to Esc",
    });

    cfg.devices.push_back(std::move(mouse));
    cfg.devices.push_back(std::move(kbd));
    return cfg;
}

}  // namespace

TEST_CASE("TuiModel dirty detection, multi-step undo/redo, and selection clamping", "[tui][model]") {
    input_remapper::TuiModel model(make_sample_config());
    REQUIRE_FALSE(model.is_dirty());
    REQUIRE_FALSE(model.can_undo());
    REQUIRE_FALSE(model.can_redo());

    // Add a mapping on device 0
    auto add_res = model.add_mapping(0, input_remapper::MappingRule{
                                            .from = {BTN_EXTRA},
                                            .to = {KEY_LEFTALT, KEY_RIGHT},
                                            .mode = input_remapper::TriggerMode::Tap,
                                            .description = "Browser Forward",
                                        });
    REQUIRE(add_res.has_value());
    REQUIRE(model.is_dirty());
    REQUIRE(model.can_undo());
    REQUIRE(model.undo_depth() == 1);
    REQUIRE(model.selected_mapping() == 2);

    // Delete last mapping -> selection clamps safely
    auto del_res = model.delete_mapping(0, 2);
    REQUIRE(del_res.has_value());
    REQUIRE(model.selected_mapping() == 1);
    REQUIRE(model.undo_depth() == 2);

    // Undo delete -> restores rule and selection
    auto u1 = model.undo();
    REQUIRE(u1.has_value());
    REQUIRE(model.config().devices[0].mappings.size() == 3);
    REQUIRE(model.selected_mapping() == 2);
    REQUIRE(model.can_redo());

    // Undo add -> back to saved baseline, so is_dirty() clears automatically!
    auto u2 = model.undo();
    REQUIRE(u2.has_value());
    REQUIRE(model.config().devices[0].mappings.size() == 2);
    REQUIRE_FALSE(model.is_dirty());
    REQUIRE_FALSE(model.can_undo());
    REQUIRE(model.redo_depth() == 2);

    // Redo restores add, then a new mutation clears redo stack
    auto r1 = model.redo();
    REQUIRE(r1.has_value());
    REQUIRE(model.is_dirty());
    REQUIRE(model.redo_depth() == 1);

    auto upd_res = model.update_settings(250, true);
    REQUIRE(upd_res.has_value());
    REQUIRE_FALSE(model.can_redo());

    // Revert to saved is itself undoable
    auto rev_res = model.revert_to_saved();
    REQUIRE(rev_res.has_value());
    REQUIRE_FALSE(model.is_dirty());
    REQUIRE(model.can_undo());

    REQUIRE(model.undo().has_value());
    REQUIRE(model.is_dirty());
    REQUIRE(model.config().grab_timeout_ms == 250);

    model.mark_saved();
    REQUIRE_FALSE(model.is_dirty());
}

TEST_CASE("TuiModel history cap and device deletion clamping", "[tui][model]") {
    input_remapper::TuiModel model(make_sample_config());

    for (uint32_t i = 1; i <= 60; ++i) {
        auto res = model.update_settings(i * 10, true);
        REQUIRE(res.has_value());
    }
    REQUIRE(model.undo_depth() == input_remapper::TuiModel::kMaxHistory);

    model.set_selected_device(1);
    REQUIRE(model.selected_device() == 1);
    REQUIRE(model.delete_device(1).has_value());
    REQUIRE(model.selected_device() == 0);
    REQUIRE(model.delete_device(0).has_value());
    REQUIRE(model.config().devices.empty());
    REQUIRE(model.selected_device() == 0);
    REQUIRE(model.selected_mapping() == 0);
}

TEST_CASE("TuiModel compute_diff accurately classifies added, modified, and removed items",
          "[tui][diff]") {
    input_remapper::TuiModel model(make_sample_config());
    REQUIRE(model.compute_diff().empty());

    // Modify settings
    REQUIRE(model.update_settings(750, false).has_value());

    // Modify existing device 1 (enable it)
    auto kbd = model.config().devices[1];
    kbd.enabled = true;
    REQUIRE(model.update_device(1, kbd).has_value());

    // Modify mapping 0 on device 0, remove mapping 1, add a new mapping
    auto rule0 = model.config().devices[0].mappings[0];
    rule0.mode = input_remapper::TriggerMode::Hold;
    REQUIRE(model.update_mapping(0, 0, rule0).has_value());
    REQUIRE(model.delete_mapping(0, 1).has_value());
    REQUIRE(model.add_mapping(0, input_remapper::MappingRule{
                                     .from = {BTN_EXTRA},
                                     .to = {KEY_LEFTCTRL, KEY_V},
                                     .mode = input_remapper::TriggerMode::Tap,
                                     .description = "Paste",
                                 })
                .has_value());

    // Add a new device
    input_remapper::DeviceProfile trackball;
    trackball.name = "Trackball";
    trackball.enabled = true;
    REQUIRE(model.add_device(std::move(trackball)).has_value());

    auto diff = model.compute_diff();
    REQUIRE_FALSE(diff.empty());
    REQUIRE(diff.added == 2);     // BTN_EXTRA rule + Trackball device
    REQUIRE(diff.modified == 4);  // grab_timeout_ms, wayland_only, Keychron enabled, BTN_SIDE rule
    REQUIRE(diff.removed == 1);   // BTN_MIDDLE rule
    REQUIRE(diff.total() == 7);
}

TEST_CASE("Live mapping draft validator checks keys, limits, and duplicate triggers", "[tui][val]") {
    const auto cfg = make_sample_config();
    const auto* mouse = &cfg.devices[0];

    // Empty fields
    auto empty_val = input_remapper::validate_mapping_draft("", "", mouse, std::nullopt);
    REQUIRE_FALSE(empty_val.can_save());
    REQUIRE(empty_val.from.empty);
    REQUIRE(empty_val.to.empty);

    // Unknown key name
    auto bad_key = input_remapper::validate_mapping_draft("NOT_A_KEY", "CTRL + C", mouse, std::nullopt);
    REQUIRE_FALSE(bad_key.from.valid);
    REQUIRE(bad_key.to.valid);
    REQUIRE_FALSE(bad_key.can_save());

    // Duplicate trigger when adding a new rule
    auto dup_add = input_remapper::validate_mapping_draft("MOUSE_SIDE", "CTRL + C", mouse, std::nullopt);
    REQUIRE(dup_add.from.valid);
    REQUIRE(dup_add.to.valid);
    REQUIRE(dup_add.duplicate_trigger);
    REQUIRE_FALSE(dup_add.can_save());

    // Same trigger IS allowed when editing that exact rule index (0)
    auto self_edit = input_remapper::validate_mapping_draft("BTN_SIDE", "CTRL + C", mouse, size_t{0});
    REQUIRE(self_edit.from.valid);
    REQUIRE(self_edit.to.valid);
    REQUIRE_FALSE(self_edit.duplicate_trigger);
    REQUIRE(self_edit.can_save());

    // Trigger colliding with OTHER rule (1) while editing index 0 is rejected
    auto other_dup = input_remapper::validate_mapping_draft("BTN_MIDDLE", "KEY_ESC", mouse, size_t{0});
    REQUIRE(other_dup.duplicate_trigger);
    REQUIRE_FALSE(other_dup.can_save());

    // Too many keys in 'from' (> 6)
    auto too_many = input_remapper::validate_mapping_draft(
        "KEY_A + KEY_B + KEY_C + KEY_D + KEY_E + KEY_F + KEY_G", "KEY_ESC", mouse, std::nullopt);
    REQUIRE_FALSE(too_many.from.valid);
}

TEST_CASE("Live device and settings draft validators", "[tui][val]") {
    REQUIRE_FALSE(input_remapper::validate_device_draft("   ", "", "").valid);
    REQUIRE_FALSE(input_remapper::validate_device_draft("Mouse", "0xZZZZ", "").valid);
    REQUIRE_FALSE(input_remapper::validate_device_draft("Mouse", "-1", "").valid);
    REQUIRE_FALSE(input_remapper::validate_device_draft("Mouse", "70000", "").valid);

    auto hex_ok = input_remapper::validate_device_draft("", "0x046d", "45108");
    REQUIRE(hex_ok.valid);
    REQUIRE(hex_ok.vendor_id == 0x046d);
    REQUIRE(hex_ok.product_id == 45108);
    REQUIRE(hex_ok.name.empty());

    // Trimmed name is returned for storage (raw form text must not be persisted).
    auto padded = input_remapper::validate_device_draft("  Mouse  ", "0x046d", "");
    REQUIRE(padded.valid);
    REQUIRE(padded.name == "Mouse");
    // Nameless / whitespace-only name with only one ID must match validate_config() (M1).
    REQUIRE_FALSE(input_remapper::validate_device_draft("   ", "0x046d", "").valid);
    auto spaces_both_ids = input_remapper::validate_device_draft("   ", "0x046d", "0xb034");
    REQUIRE(spaces_both_ids.valid);
    REQUIRE(spaces_both_ids.name.empty());

    // Control characters and overlong names are rejected to match validate_config() (M1).
    std::string with_ctrl = "Mouse";
    with_ctrl.push_back('\x1b');
    REQUIRE_FALSE(input_remapper::validate_device_draft(with_ctrl, "", "").valid);
    REQUIRE_FALSE(input_remapper::validate_device_draft(std::string(257, 'a'), "", "").valid);

    REQUIRE_FALSE(input_remapper::validate_settings_draft("").has_value());
    REQUIRE_FALSE(input_remapper::validate_settings_draft("-5").has_value());
    REQUIRE_FALSE(input_remapper::validate_settings_draft("10001").has_value());
    REQUIRE_FALSE(input_remapper::validate_settings_draft("500ms").has_value());
    REQUIRE(input_remapper::validate_settings_draft(" 500 ").value() == 500);
}

TEST_CASE("Hardware status and profile matching mirror daemon match_profile semantics",
          "[tui][hardware]") {
    const auto cfg = make_sample_config();
    const auto& mouse_prof = cfg.devices[0];
    const auto& kbd_prof = cfg.devices[1];

    input_remapper::ipc::DeviceInfo hw_mouse{
        .path = "/dev/input/event5",
        .name = "Logitech MX Master 3S",
        .vendor_id = 0x046d,
        .product_id = 0xb034,
        .is_keyboard = false,
        .is_mouse = true,
        .grabbed = true,
        .matched_profile = "Logitech MX Master",
    };
    input_remapper::ipc::DeviceInfo hw_kbd{
        .path = "/dev/input/event3",
        .name = "keychron k2 pro",
        .vendor_id = 0x3434,
        .product_id = 0x0221,
        .is_keyboard = true,
        .is_mouse = false,
        .grabbed = false,
        .matched_profile = "Keychron",
    };
    std::vector<input_remapper::ipc::DeviceInfo> detected{hw_mouse, hw_kbd};

    REQUIRE(input_remapper::device_hardware_status(mouse_prof, false, detected) ==
            input_remapper::DeviceHardwareStatus::Offline);
    REQUIRE(input_remapper::device_hardware_status(mouse_prof, true, detected) ==
            input_remapper::DeviceHardwareStatus::Grabbed);
    REQUIRE(input_remapper::device_hardware_status(kbd_prof, true, detected) ==
            input_remapper::DeviceHardwareStatus::Connected);

    input_remapper::DeviceProfile missing;
    missing.name = "Nonexistent Mouse";
    REQUIRE(input_remapper::device_hardware_status(missing, true, detected) ==
            input_remapper::DeviceHardwareStatus::Unplugged);

    REQUIRE(input_remapper::profile_covers_device(cfg, hw_mouse) == "Logitech MX Master");
    REQUIRE(input_remapper::profile_covers_device(cfg, hw_kbd) == "Keychron");
}

TEST_CASE("TuiModel trims device names and rejects duplicate profiles", "[tui][model]") {
    input_remapper::TuiModel model(make_sample_config());

    input_remapper::DeviceProfile pad;
    pad.name = "  Trackball  ";
    pad.vendor_id = 0x1234;
    REQUIRE(model.add_device(pad).has_value());
    REQUIRE(model.config().devices.back().name == "Trackball");

    // Exact duplicate (name compared case-insensitively) is rejected without
    // touching undo history.
    const size_t depth_before = model.undo_depth();
    input_remapper::DeviceProfile dup;
    dup.name = "logitech mx master";
    dup.vendor_id = 0x046d;
    dup.product_id = 0xb034;
    REQUIRE_FALSE(model.add_device(dup).has_value());
    REQUIRE(model.undo_depth() == depth_before);

    // Editing a profile into collision with another profile is rejected.
    auto collide = model.config().devices[1];
    collide.name = "LOGITECH MX MASTER";
    collide.vendor_id = 0x046d;
    collide.product_id = 0xb034;
    REQUIRE_FALSE(model.update_device(1, collide).has_value());

    // Editing a profile while keeping its own identity (with padded name) works.
    auto self = model.config().devices[1];
    self.name = "  Keychron  ";
    self.enabled = true;
    REQUIRE(model.update_device(1, self).has_value());
    REQUIRE(model.config().devices[1].name == "Keychron");
    REQUIRE(model.config().devices[1].enabled);

    // Simulate the TUI commit sequence: the UI-owned index changes first, then
    // the model commit must reset the mapping selection on a device switch.
    model.set_selected_device(0);
    model.set_selected_mapping(1);
    REQUIRE(model.selected_mapping() == 1);
    int ui_selected_device = 1;
    model.set_selected_device(ui_selected_device);
    REQUIRE(model.selected_device() == 1);
    REQUIRE(model.selected_mapping() == 0);
}

TEST_CASE("TuiModel compute_diff only pairs by name when it is unique", "[tui][diff]") {
    {
        input_remapper::AppConfig cfg;
        input_remapper::DeviceProfile dev;
        dev.name = "Mouse";
        dev.vendor_id = 1;
        cfg.devices.push_back(dev);
        input_remapper::TuiModel model(cfg);
        auto upd = model.config().devices[0];
        upd.vendor_id = 2;
        REQUIRE(model.update_device(0, upd).has_value());
        auto diff = model.compute_diff();
        REQUIRE(diff.modified == 1);
        REQUIRE(diff.added == 0);
        REQUIRE(diff.removed == 0);
    }
    {
        input_remapper::AppConfig cfg;
        for (uint16_t vid : {uint16_t{1}, uint16_t{2}}) {
            input_remapper::DeviceProfile dev;
            dev.name = "Mouse";
            dev.vendor_id = vid;
            cfg.devices.push_back(dev);
        }
        input_remapper::TuiModel model(cfg);
        REQUIRE(model.delete_device(0).has_value());
        for (uint16_t vid : {uint16_t{3}, uint16_t{4}}) {
            input_remapper::DeviceProfile dev;
            dev.name = "Mouse";
            dev.vendor_id = vid;
            REQUIRE(model.add_device(dev).has_value());
        }
        auto diff = model.compute_diff();
        REQUIRE(diff.added == 2);
        REQUIRE(diff.removed == 1);
        REQUIRE(diff.modified == 0);
    }
}

TEST_CASE("device draft VID/PID parsing is decimal unless 0x-prefixed (M6)", "[tui][val]") {
    auto v = input_remapper::validate_device_draft("Mouse", "010", "0x10");
    REQUIRE(v.valid);
    REQUIRE(v.vendor_id == 10);
    REQUIRE(v.product_id == 16);
    auto v2 = input_remapper::validate_device_draft("Mouse", "08", "09");
    REQUIRE(v2.valid);
    REQUIRE(v2.vendor_id == 8);
    REQUIRE(v2.product_id == 9);
}

TEST_CASE("compute_diff ignores trigger reorder and case-only renames are modifications (L7)",
          "[tui][diff]") {
    input_remapper::AppConfig cfg;
    input_remapper::DeviceProfile dev;
    dev.name = "Mouse";
    dev.mappings.push_back(input_remapper::MappingRule{
        .from = {KEY_LEFTALT, KEY_H},
        .to = {KEY_LEFT},
        .mode = input_remapper::TriggerMode::Hold,
        .description = "chord",
    });
    cfg.devices.push_back(dev);
    input_remapper::TuiModel model(cfg);

    auto reordered = model.config().devices[0].mappings[0];
    reordered.from = {KEY_H, KEY_LEFTALT};
    REQUIRE(model.update_mapping(0, 0, reordered).has_value());
    // Pure trigger reorder is canonical-equal: no spurious "modified".
    REQUIRE(model.compute_diff().empty());

    auto renamed = model.config().devices[0];
    renamed.name = "MOUSE";
    REQUIRE(model.update_device(0, renamed).has_value());
    auto diff = model.compute_diff();
    REQUIRE(diff.added == 0);
    REQUIRE(diff.removed == 0);
    REQUIRE(diff.modified == 1);  // the rename itself
}

TEST_CASE("All common mapping presets parse cleanly and pass validate_config", "[tui][presets]") {
    auto presets = input_remapper::common_mapping_presets();
    REQUIRE_FALSE(presets.empty());

    for (const auto& p : presets) {
        auto from_codes = input_remapper::parse_key_combo_string(p.from);
        auto to_codes = input_remapper::parse_key_combo_string(p.to);
        REQUIRE(from_codes.has_value());
        REQUIRE(to_codes.has_value());

        input_remapper::AppConfig cfg;
        input_remapper::DeviceProfile dev;
        dev.name = "Test Device";
        dev.mappings.push_back(input_remapper::MappingRule{
            .from = *from_codes,
            .to = *to_codes,
            .mode = p.mode,
            .description = std::string(p.description),
        });
        cfg.devices.push_back(std::move(dev));
        REQUIRE(input_remapper::validate_config(cfg).has_value());
    }
}
