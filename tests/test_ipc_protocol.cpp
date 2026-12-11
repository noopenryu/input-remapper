#include "common/ipc_protocol.hpp"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("IPC command encode/decode round-trip", "[ipc]") {
    auto cmd1 = umr::ipc::parse_command("STATUS\n");
    REQUIRE(cmd1.has_value());
    REQUIRE(cmd1->kind == umr::ipc::CommandKind::Status);

    auto cmd2 = umr::ipc::parse_command("RELOAD /tmp/my.yaml\n");
    REQUIRE(cmd2.has_value());
    REQUIRE(cmd2->kind == umr::ipc::CommandKind::Reload);
    REQUIRE(cmd2->arg == "/tmp/my.yaml");

    REQUIRE(umr::ipc::encode_command(umr::ipc::CommandKind::ListDevices) == "LIST_DEVICES\n");
    REQUIRE(umr::ipc::encode_command(umr::ipc::CommandKind::Reload, "/etc/cfg.yaml") ==
            "RELOAD /etc/cfg.yaml\n");

    REQUIRE_FALSE(umr::ipc::parse_command("   ").has_value());
    REQUIRE_FALSE(umr::ipc::parse_command("UNKNOWN_CMD").has_value());
}

TEST_CASE("IPC status, device info, capture, and monitor round-trip", "[ipc]") {
    umr::ipc::DaemonStatus st{true, "/etc/ubuntu-mouse-remap/config.yaml", 42, 2, 12345};
    auto st_wire = umr::ipc::encode_status(st);
    auto st_dec = umr::ipc::decode_status(st_wire);
    REQUIRE(st_dec.has_value());
    REQUIRE(st_dec->paused == true);
    REQUIRE(st_dec->uptime_sec == 42);
    REQUIRE(st_dec->active_devices == 2);
    REQUIRE(st_dec->events_processed == 12345);
    REQUIRE(st_dec->config_path == "/etc/ubuntu-mouse-remap/config.yaml");

    umr::ipc::DeviceInfo dev{"/dev/input/event4", "MX Master 3S", 0x046d, 0xb034, false, true, true, "MX Master"};
    auto dev_wire = umr::ipc::encode_device_info(dev);
    auto dev_dec = umr::ipc::decode_device_info(dev_wire);
    REQUIRE(dev_dec.has_value());
    REQUIRE(dev_dec->path == "/dev/input/event4");
    REQUIRE(dev_dec->name == "MX Master 3S");
    REQUIRE(dev_dec->vendor_id == 0x046d);
    REQUIRE(dev_dec->product_id == 0xb034);
    REQUIRE_FALSE(dev_dec->is_keyboard);
    REQUIRE(dev_dec->is_mouse);
    REQUIRE(dev_dec->grabbed);
    REQUIRE(dev_dec->matched_profile == "MX Master");

    umr::ipc::CaptureEvent cap{"MX Master 3S", "BTN_SIDE", 1};
    auto cap_dec = umr::ipc::decode_capture_event(umr::ipc::encode_capture_event(cap));
    REQUIRE(cap_dec.has_value());
    REQUIRE(cap_dec->device_name == "MX Master 3S");
    REQUIRE(cap_dec->key_name == "BTN_SIDE");
    REQUIRE(cap_dec->value == 1);

    umr::ipc::MonitorEvent mon{"Keychron", "KEY_CAPSLOCK:1", "KEY_ESC:1"};
    auto mon_dec = umr::ipc::decode_monitor_event(umr::ipc::encode_monitor_event(mon));
    REQUIRE(mon_dec.has_value());
    REQUIRE(mon_dec->device_name == "Keychron");
    REQUIRE(mon_dec->input_desc == "KEY_CAPSLOCK:1");
    REQUIRE(mon_dec->output_desc == "KEY_ESC:1");

    REQUIRE_FALSE(umr::ipc::decode_capture_event("BAD LINE").has_value());
    REQUIRE_FALSE(umr::ipc::decode_monitor_event("CAPTURE foo\tbar\t1").has_value());
}

TEST_CASE("IPC parsing rejects garbage the old lenient decoders accepted (M9)", "[ipc]") {
    // Unexpected arguments on no-arg verbs.
    REQUIRE_FALSE(umr::ipc::parse_command("PAUSE garbage arg").has_value());
    REQUIRE_FALSE(umr::ipc::parse_command("STATUS extra").has_value());
    auto reload_any = umr::ipc::parse_command("RELOAD /some/path.yaml");
    REQUIRE(reload_any.has_value());  // daemon-side policy decides the path

    // Status: missing OK, garbage booleans, missing/duplicate/unknown fields.
    REQUIRE_FALSE(umr::ipc::decode_status("OK paused=2\tuptime=1\tdevices=1\tevents=1\tconfig=x").has_value());
    REQUIRE_FALSE(umr::ipc::decode_status("x=1").has_value());
    REQUIRE_FALSE(umr::ipc::decode_status("paused=1").has_value());
    REQUIRE_FALSE(umr::ipc::decode_status("OK paused=1\tuptime=1").has_value());
    REQUIRE_FALSE(umr::ipc::decode_status(
        "OK paused=1\tpaused=0\tuptime=1\tdevices=1\tevents=1\tconfig=x").has_value());
    REQUIRE_FALSE(umr::ipc::decode_status(
        "OK paused=1\tuptime=1\tdevices=1\tevents=1\tconfig=x\tbogus=1").has_value());

    // Device line: exactly 8 fields, strict booleans.
    REQUIRE_FALSE(umr::ipc::decode_device_info("/dev/input/e0\tMouse\t046d\t1234\t1\t0\t1\tProf\textra").has_value());
    REQUIRE_FALSE(umr::ipc::decode_device_info("/dev/input/e0\tMouse\t046d\t1234\t2\t0\t1\tProf").has_value());
    REQUIRE_FALSE(umr::ipc::decode_device_info("/dev/input/e0\tMouse\t046d\t1234\t1\t0\t1").has_value());

    // Capture: value range and non-empty fields.
    REQUIRE_FALSE(umr::ipc::decode_capture_event("CAPTURE Mouse\tBTN_A\t-1").has_value());
    REQUIRE_FALSE(umr::ipc::decode_capture_event("CAPTURE Mouse\tBTN_A\t9").has_value());
    REQUIRE_FALSE(umr::ipc::decode_capture_event("CAPTURE Mouse\t\t1").has_value());
}

TEST_CASE("sanitize_field strips ESC/control bytes; trailing spaces survive (M9/M10)", "[ipc]") {
    std::string dirty = "Dev\x1b[2Jice\tName\n";
    std::string clean = umr::ipc::sanitize_field(dirty);
    REQUIRE(clean.find('\x1b') == std::string::npos);
    REQUIRE(clean.find('\t') == std::string::npos);
    REQUIRE(clean.find('\n') == std::string::npos);

    umr::ipc::DaemonStatus st{false, "/etc/some path/config.yaml ", 1, 0, 0};
    auto wire = umr::ipc::encode_status(st);
    auto dec = umr::ipc::decode_status(wire);
    REQUIRE(dec.has_value());
    REQUIRE(dec->config_path == "/etc/some path/config.yaml ");
}
