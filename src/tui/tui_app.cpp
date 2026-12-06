#include "tui/tui_app.hpp"

#include "common/key_codes.hpp"
#include "tui/ipc_client.hpp"

#include <algorithm>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <format>
#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <mutex>
#include <print>
#include <set>
#include <string>
#include <vector>

namespace umr {
namespace {

enum class ModalKind {
    None,
    EditMapping,
    AddDevice,
    Monitor,
};

struct TuiState {
    AppConfig config;
    std::string config_path;
    bool dirty{false};
    std::string status_banner{"Ready"};

    bool daemon_connected{false};
    ipc::DaemonStatus daemon_status;
    std::vector<ipc::DeviceInfo> detected_devices;

    int selected_device{0};
    int selected_mapping{0};
    std::vector<std::string> device_labels;
    std::vector<std::string> mapping_labels;

    ModalKind modal{ModalKind::None};

    // Edit/Add Mapping Modal fields
    bool editing_existing{false};
    size_t edit_mapping_index{0};
    std::string form_from;
    std::string form_to;
    std::string form_desc;
    int form_mode{0};  // 0 = hold, 1 = tap
    std::string form_error;

    // Capture state
    bool capturing{false};
    bool capture_target_to{false};
    std::string capture_hint;
    std::mutex capture_mu;
    std::vector<std::string> captured_chord;
    std::set<std::string> held_during_capture;

    // Add Device Modal fields
    int selected_detected{0};
    std::vector<std::string> detected_labels;
    std::string custom_device_name;

    // Monitor Modal state
    std::mutex monitor_mu;
    std::deque<std::string> monitor_lines;
};

void rebuild_device_labels(TuiState& st) {
    st.device_labels.clear();
    if (st.config.devices.empty()) {
        st.selected_device = 0;
        return;
    }
    for (const auto& dev : st.config.devices) {
        std::string badge = dev.enabled ? "[ON] " : "[OFF]";
        std::string label = std::format("{} {} ({})", badge, dev.name, dev.mappings.size());
        st.device_labels.push_back(std::move(label));
    }
    if (st.selected_device >= static_cast<int>(st.device_labels.size())) {
        st.selected_device = static_cast<int>(st.device_labels.size()) - 1;
    }
    if (st.selected_device < 0) {
        st.selected_device = 0;
    }
}

void rebuild_mapping_labels(TuiState& st) {
    st.mapping_labels.clear();
    if (st.config.devices.empty() ||
        st.selected_device < 0 ||
        st.selected_device >= static_cast<int>(st.config.devices.size())) {
        st.selected_mapping = 0;
        return;
    }
    const auto& mappings = st.config.devices[static_cast<size_t>(st.selected_device)].mappings;
    for (const auto& rule : mappings) {
        std::string from_str = format_key_combo(rule.from);
        std::string to_str = format_key_combo(rule.to);
        std::string mode_str(trigger_mode_to_string(rule.mode));
        std::string line = std::format("{:<24} -> {:<28} [{}] {}",
                                       from_str, to_str, mode_str, rule.description);
        st.mapping_labels.push_back(std::move(line));
    }
    if (st.selected_mapping >= static_cast<int>(st.mapping_labels.size())) {
        st.selected_mapping = static_cast<int>(st.mapping_labels.size()) - 1;
    }
    if (st.selected_mapping < 0) {
        st.selected_mapping = 0;
    }
}

void refresh_daemon_state(TuiState& st, const IpcClient& client) {
    auto status_res = client.get_status();
    if (status_res) {
        st.daemon_connected = true;
        st.daemon_status = *status_res;
        if (auto devs = client.list_devices(); devs) {
            st.detected_devices = std::move(*devs);
        }
    } else {
        st.daemon_connected = false;
        st.detected_devices.clear();
    }

    st.detected_labels.clear();
    for (const auto& d : st.detected_devices) {
        std::string kinds;
        if (d.is_keyboard) kinds += "KBD ";
        if (d.is_mouse) kinds += "MOUSE ";
        st.detected_labels.push_back(
            std::format("{} [{:04x}:{:04x}] {}({})",
                        d.name, d.vendor_id, d.product_id, kinds, d.path));
    }
}

std::string join_captured(const std::vector<std::string>& keys) {
    std::string out;
    for (size_t i = 0; i < keys.size(); ++i) {
        if (i > 0) out += " + ";
        out += keys[i];
    }
    return out;
}

}  // namespace

bool is_wayland_session() {
    const char* wayland_display = std::getenv("WAYLAND_DISPLAY");
    if (wayland_display != nullptr && *wayland_display != '\0') {
        return true;
    }
    const char* session_type = std::getenv("XDG_SESSION_TYPE");
    return session_type != nullptr && std::string_view(session_type) == "wayland";
}

int run_tui(const TuiOptions& opts) {
    TuiState st;
    st.config_path = opts.config_path;

    std::error_code ec;
    if (std::filesystem::exists(opts.config_path, ec)) {
        auto loaded = load_config(opts.config_path);
        if (!loaded) {
            std::println(stderr, "Error loading '{}': {}", opts.config_path, loaded.error());
            return 1;
        }
        st.config = std::move(*loaded);
        st.status_banner = std::format("Loaded '{}'", opts.config_path);
    } else {
        st.config = AppConfig{};
        st.status_banner =
            std::format("New config (file '{}' will be created on save)", opts.config_path);
    }

    if (st.config.wayland_only && !opts.ignore_wayland_check && !is_wayland_session()) {
        std::println(stderr,
                     "ubuntu-mouse-remap is configured for Wayland only (WAYLAND_DISPLAY / "
                     "XDG_SESSION_TYPE=wayland not detected). Pass --ignore-wayland-check to override.");
        return 1;
    }

    IpcClient client(opts.socket_path);
    IpcClient::StreamSession stream;
    refresh_daemon_state(st, client);
    rebuild_device_labels(st);
    rebuild_mapping_labels(st);

    using namespace ftxui;
    auto screen = ScreenInteractive::Fullscreen();

    // Main panel controls
    auto device_menu = Menu(&st.device_labels, &st.selected_device);
    auto mapping_menu = Menu(&st.mapping_labels, &st.selected_mapping);

    auto open_add_mapping = [&] {
        if (st.config.devices.empty()) {
            st.status_banner = "Add a device profile first";
            return;
        }
        st.editing_existing = false;
        st.form_from.clear();
        st.form_to.clear();
        st.form_desc.clear();
        st.form_mode = 0;
        st.form_error.clear();
        st.capturing = false;
        st.modal = ModalKind::EditMapping;
    };

    auto open_edit_mapping = [&] {
        if (st.config.devices.empty()) return;
        auto& mappings = st.config.devices[static_cast<size_t>(st.selected_device)].mappings;
        if (mappings.empty() || st.selected_mapping < 0 ||
            st.selected_mapping >= static_cast<int>(mappings.size())) {
            return;
        }
        const auto& rule = mappings[static_cast<size_t>(st.selected_mapping)];
        st.editing_existing = true;
        st.edit_mapping_index = static_cast<size_t>(st.selected_mapping);
        st.form_from = format_key_combo(rule.from);
        st.form_to = format_key_combo(rule.to);
        st.form_desc = rule.description;
        st.form_mode = (rule.mode == TriggerMode::Tap) ? 1 : 0;
        st.form_error.clear();
        st.capturing = false;
        st.modal = ModalKind::EditMapping;
    };

    auto delete_mapping = [&] {
        if (st.config.devices.empty()) return;
        auto& mappings = st.config.devices[static_cast<size_t>(st.selected_device)].mappings;
        if (mappings.empty() || st.selected_mapping < 0 ||
            st.selected_mapping >= static_cast<int>(mappings.size())) {
            return;
        }
        mappings.erase(mappings.begin() + st.selected_mapping);
        st.dirty = true;
        rebuild_device_labels(st);
        rebuild_mapping_labels(st);
        st.status_banner = "Mapping removed (press 's' to save & apply)";
    };

    auto save_and_reload = [&] {
        if (auto saved = save_config_atomic(st.config_path, st.config); !saved) {
            st.status_banner = std::format("Save failed: {}", saved.error());
            return;
        }
        st.dirty = false;
        if (st.daemon_connected) {
            if (auto rel = client.reload(st.config_path); !rel) {
                st.status_banner = std::format("Saved, but daemon reload failed: {}", rel.error());
                return;
            }
            refresh_daemon_state(st, client);
            st.status_banner = "Saved config and reloaded daemon!";
        } else {
            st.status_banner = std::format("Saved config to '{}' (daemon offline)", st.config_path);
        }
    };

    auto toggle_pause = [&] {
        if (!st.daemon_connected) {
            st.status_banner = "Daemon offline";
            return;
        }
        bool next_paused = !st.daemon_status.paused;
        if (auto res = client.set_paused(next_paused); !res) {
            st.status_banner = std::format("Pause toggle failed: {}", res.error());
            return;
        }
        refresh_daemon_state(st, client);
        st.status_banner = next_paused ? "Remapping PAUSED" : "Remapping RESUMED";
    };

    auto open_add_device = [&] {
        refresh_daemon_state(st, client);
        st.custom_device_name.clear();
        st.selected_detected = 0;
        st.modal = ModalKind::AddDevice;
    };

    auto toggle_device_enabled = [&] {
        if (st.config.devices.empty()) return;
        auto& dev = st.config.devices[static_cast<size_t>(st.selected_device)];
        dev.enabled = !dev.enabled;
        st.dirty = true;
        rebuild_device_labels(st);
        st.status_banner = std::format("Device '{}' {}", dev.name, dev.enabled ? "enabled" : "disabled");
    };

    auto remove_device = [&] {
        if (st.config.devices.empty()) return;
        auto name = st.config.devices[static_cast<size_t>(st.selected_device)].name;
        st.config.devices.erase(st.config.devices.begin() + st.selected_device);
        st.dirty = true;
        rebuild_device_labels(st);
        rebuild_mapping_labels(st);
        st.status_banner = std::format("Removed profile '{}'", name);
    };

    auto open_monitor = [&] {
        if (!st.daemon_connected) {
            st.status_banner = "Cannot monitor: daemon is offline";
            return;
        }
        {
            std::scoped_lock lk(st.monitor_mu);
            st.monitor_lines.clear();
        }
        auto res = stream.start_monitor(
            opts.socket_path,
            [&](const ipc::MonitorEvent& ev) {
                {
                    std::scoped_lock lk(st.monitor_mu);
                    st.monitor_lines.push_back(
                        std::format("[{}] {} -> {}", ev.device_name, ev.input_desc, ev.output_desc));
                    while (st.monitor_lines.size() > 50) {
                        st.monitor_lines.pop_front();
                    }
                }
                screen.PostEvent(Event::Custom);
            },
            [&](const std::string& err) {
                {
                    std::scoped_lock lk(st.monitor_mu);
                    st.monitor_lines.push_back(std::format("! {}", err));
                }
                screen.PostEvent(Event::Custom);
            });
        if (!res) {
            st.status_banner = res.error();
            return;
        }
        st.modal = ModalKind::Monitor;
    };

    // Main buttons
    auto btn_add_dev = Button("+ Device", open_add_device);
    auto btn_toggle_dev = Button("Enable/Disable", toggle_device_enabled);
    auto btn_del_dev = Button("- Device", remove_device);

    auto btn_add_map = Button("Add [a]", open_add_mapping);
    auto btn_edit_map = Button("Edit [e]", open_edit_mapping);
    auto btn_del_map = Button("Delete [d]", delete_mapping);
    auto btn_save = Button("Save & Apply [s]", save_and_reload);
    auto btn_pause = Button("Pause/Resume [p]", toggle_pause);
    auto btn_monitor = Button("Monitor [m]", open_monitor);
    auto btn_quit = Button("Quit [q]", [&] { screen.Exit(); });

    auto main_container = Container::Vertical({
        Container::Horizontal({
            Container::Vertical({
                device_menu,
                Container::Horizontal({btn_add_dev, btn_toggle_dev, btn_del_dev}),
            }),
            Container::Vertical({
                mapping_menu,
                Container::Horizontal({btn_add_map, btn_edit_map, btn_del_map}),
            }),
        }),
        Container::Horizontal({btn_save, btn_pause, btn_monitor, btn_quit}),
    });

    // Edit Mapping Modal controls
    std::vector<std::string> mode_entries{"Hold", "Tap"};
    auto input_from = Input(&st.form_from, "e.g. BTN_SIDE or KEY_LEFTALT + KEY_H");
    auto input_to = Input(&st.form_to, "e.g. KEY_LEFTCTRL + KEY_C");
    auto input_desc = Input(&st.form_desc, "Optional description");
    auto mode_toggle = Radiobox(&mode_entries, &st.form_mode);

    auto start_capture = [&](bool for_to) {
        if (!st.daemon_connected) {
            st.form_error = "Daemon offline: type key names manually (e.g. BTN_SIDE)";
            return;
        }
        {
            std::scoped_lock lk(st.capture_mu);
            st.captured_chord.clear();
            st.held_during_capture.clear();
            st.capture_target_to = for_to;
            st.capture_hint = "Press key or mouse button now (release to apply)...";
            st.capturing = true;
        }
        auto res = stream.start_capture(
            opts.socket_path,
            [&](const ipc::CaptureEvent& ev) {
                bool finish = false;
                std::string result_text;
                {
                    std::scoped_lock lk(st.capture_mu);
                    if (!st.capturing) return;
                    if (ev.value == 1) {
                        st.held_during_capture.insert(ev.key_name);
                        if (std::ranges::find(st.captured_chord, ev.key_name) ==
                            st.captured_chord.end()) {
                            st.captured_chord.push_back(ev.key_name);
                        }
                        st.capture_hint = std::format("Captured: {} (release to confirm)",
                                                      join_captured(st.captured_chord));
                    } else if (ev.value == 0) {
                        st.held_during_capture.erase(ev.key_name);
                        if (!st.captured_chord.empty() && st.held_during_capture.empty()) {
                            result_text = join_captured(st.captured_chord);
                            st.capturing = false;
                            finish = true;
                        }
                    }
                }
                if (finish) {
                    if (for_to) {
                        st.form_to = result_text;
                    } else {
                        st.form_from = result_text;
                    }
                    stream.stop();
                }
                screen.PostEvent(Event::Custom);
            },
            [&](const std::string& err) {
                {
                    std::scoped_lock lk(st.capture_mu);
                    st.capturing = false;
                    st.form_error = err;
                }
                screen.PostEvent(Event::Custom);
            });
        if (!res) {
            st.capturing = false;
            st.form_error = res.error();
        }
    };

    auto btn_rec_from = Button("Record From", [&] { start_capture(false); });
    auto btn_rec_to = Button("Record To", [&] { start_capture(true); });
    auto btn_modal_ok = Button("Save Rule", [&] {
        auto parsed_from = parse_key_combo_string(st.form_from);
        if (!parsed_from) {
            st.form_error = std::format("Invalid 'From': {}", parsed_from.error());
            return;
        }
        auto parsed_to = parse_key_combo_string(st.form_to);
        if (!parsed_to) {
            st.form_error = std::format("Invalid 'To': {}", parsed_to.error());
            return;
        }
        if (parsed_from->size() > 6 || parsed_to->size() > 8) {
            st.form_error = "Too many keys in combination";
            return;
        }

        MappingRule rule;
        rule.from = std::move(*parsed_from);
        rule.to = std::move(*parsed_to);
        rule.mode = (st.form_mode == 1) ? TriggerMode::Tap : TriggerMode::Hold;
        rule.description = st.form_desc;

        auto& dev = st.config.devices[static_cast<size_t>(st.selected_device)];
        auto backup = dev.mappings;
        if (st.editing_existing) {
            dev.mappings[st.edit_mapping_index] = std::move(rule);
        } else {
            dev.mappings.push_back(std::move(rule));
        }
        if (auto valid = validate_config(st.config); !valid) {
            dev.mappings = std::move(backup);
            st.form_error = valid.error();
            return;
        }

        stream.stop();
        st.capturing = false;
        st.dirty = true;
        st.modal = ModalKind::None;
        rebuild_device_labels(st);
        rebuild_mapping_labels(st);
        st.status_banner = "Rule updated (press 's' to save & apply)";
    });
    auto btn_modal_cancel = Button("Cancel", [&] {
        stream.stop();
        st.capturing = false;
        st.modal = ModalKind::None;
    });

    auto edit_modal_container = Container::Vertical({
        Container::Horizontal({input_from, btn_rec_from}),
        Container::Horizontal({input_to, btn_rec_to}),
        mode_toggle,
        input_desc,
        Container::Horizontal({btn_modal_ok, btn_modal_cancel}),
    });

    // Add Device Modal controls
    auto detected_menu = Menu(&st.detected_labels, &st.selected_detected);
    auto input_custom_dev = Input(&st.custom_device_name, "Custom device name substring");
    auto btn_add_detected = Button("Add Selected", [&] {
        if (st.detected_devices.empty() || st.selected_detected < 0 ||
            st.selected_detected >= static_cast<int>(st.detected_devices.size())) {
            return;
        }
        const auto& picked = st.detected_devices[static_cast<size_t>(st.selected_detected)];
        DeviceProfile prof;
        prof.name = picked.name;
        prof.vendor_id = picked.vendor_id;
        prof.product_id = picked.product_id;
        prof.enabled = true;
        st.config.devices.push_back(std::move(prof));
        st.selected_device = static_cast<int>(st.config.devices.size()) - 1;
        st.dirty = true;
        st.modal = ModalKind::None;
        rebuild_device_labels(st);
        rebuild_mapping_labels(st);
        st.status_banner = "Added detected device profile";
    });
    auto btn_add_custom = Button("Add Custom Name", [&] {
        if (st.custom_device_name.empty()) {
            return;
        }
        DeviceProfile prof;
        prof.name = st.custom_device_name;
        prof.enabled = true;
        st.config.devices.push_back(std::move(prof));
        st.selected_device = static_cast<int>(st.config.devices.size()) - 1;
        st.dirty = true;
        st.modal = ModalKind::None;
        rebuild_device_labels(st);
        rebuild_mapping_labels(st);
        st.status_banner = "Added custom device profile";
    });
    auto btn_dev_cancel = Button("Cancel", [&] { st.modal = ModalKind::None; });

    auto add_dev_modal_container = Container::Vertical({
        detected_menu,
        btn_add_detected,
        input_custom_dev,
        Container::Horizontal({btn_add_custom, btn_dev_cancel}),
    });

    // Monitor Modal controls
    auto btn_close_monitor = Button("Close [Esc]", [&] {
        stream.stop();
        st.modal = ModalKind::None;
    });
    auto monitor_modal_container = Container::Vertical({btn_close_monitor});

    int active_modal_idx = 0;
    auto root_container = Container::Tab(
        {main_container, edit_modal_container, add_dev_modal_container, monitor_modal_container},
        &active_modal_idx);

    int last_selected_dev = st.selected_device;

    auto renderer = Renderer(root_container, [&] {
        if (st.selected_device != last_selected_dev) {
            last_selected_dev = st.selected_device;
            rebuild_mapping_labels(st);
        }

        switch (st.modal) {
            case ModalKind::None:
                active_modal_idx = 0;
                break;
            case ModalKind::EditMapping:
                active_modal_idx = 1;
                break;
            case ModalKind::AddDevice:
                active_modal_idx = 2;
                break;
            case ModalKind::Monitor:
                active_modal_idx = 3;
                break;
        }

        Element daemon_badge;
        if (!st.daemon_connected) {
            daemon_badge = text(" ○ Daemon Offline ") | color(Color::Red) | bold;
        } else if (st.daemon_status.paused) {
            daemon_badge = text(" ⏸ Paused ") | color(Color::Yellow) | bold;
        } else {
            daemon_badge = text(std::format(" ● Active ({} grabbed) ",
                                            st.daemon_status.active_devices)) |
                           color(Color::Green) | bold;
        }

        auto header = hbox({
            text(" ubuntu-mouse-remap ") | bold | color(Color::Cyan),
            text("│"),
            daemon_badge,
            filler(),
            text(std::format("{}{} ", st.config_path, st.dirty ? "*" : "")) | dim,
        });

        auto left_panel = vbox({
            text(" Device Profiles ") | bold | center,
            separator(),
            (st.device_labels.empty()
                 ? text(" (no devices configured)") | dim | flex
                 : device_menu->Render() | vscroll_indicator | frame | flex),
            separator(),
            hbox({btn_add_dev->Render(), btn_toggle_dev->Render(), btn_del_dev->Render()}),
        }) | border | size(WIDTH, EQUAL, 38);

        std::string right_title = " Mappings ";
        if (!st.config.devices.empty() && st.selected_device >= 0 &&
            st.selected_device < static_cast<int>(st.config.devices.size())) {
            right_title = std::format(
                " Mappings: {} ",
                st.config.devices[static_cast<size_t>(st.selected_device)].name);
        }

        auto right_panel = vbox({
            text(right_title) | bold | center,
            separator(),
            (st.mapping_labels.empty()
                 ? text(" (no mappings — press 'a' to add)") | dim | flex
                 : mapping_menu->Render() | vscroll_indicator | frame | flex),
            separator(),
            hbox({btn_add_map->Render(), btn_edit_map->Render(), btn_del_map->Render()}),
        }) | border | flex;

        auto footer = vbox({
            hbox({btn_save->Render(), btn_pause->Render(), btn_monitor->Render(),
                  filler(), btn_quit->Render()}),
            hbox({
                text(" Status: ") | bold,
                text(st.status_banner),
                filler(),
                text("Wayland evdev/uinput ") | dim,
            }),
        });

        Element base = vbox({
            header | border,
            hbox({left_panel, right_panel}) | flex,
            footer | border,
        });

        if (st.modal == ModalKind::EditMapping) {
            std::string cap_text;
            bool is_cap = false;
            {
                std::scoped_lock lk(st.capture_mu);
                is_cap = st.capturing;
                cap_text = st.capture_hint;
            }
            auto modal_box = vbox({
                text(st.editing_existing ? " Edit Mapping " : " Add Mapping ") | bold | center,
                separator(),
                hbox({text(" From: ") | size(WIDTH, EQUAL, 13), input_from->Render() | flex,
                      btn_rec_from->Render()}),
                hbox({text(" To:   ") | size(WIDTH, EQUAL, 13), input_to->Render() | flex,
                      btn_rec_to->Render()}),
                hbox({text(" Mode: ") | size(WIDTH, EQUAL, 13), mode_toggle->Render()}),
                hbox({text(" Desc: ") | size(WIDTH, EQUAL, 13), input_desc->Render() | flex}),
                is_cap ? (text(cap_text) | color(Color::Yellow) | bold) : text(""),
                st.form_error.empty() ? text("") : (text(st.form_error) | color(Color::Red)),
                separator(),
                hbox({filler(), btn_modal_ok->Render(), btn_modal_cancel->Render()}),
            }) | border | clear_under | size(WIDTH, GREATER_THAN, 66) | center;
            return dbox({base, modal_box});
        }

        if (st.modal == ModalKind::AddDevice) {
            auto modal_box = vbox({
                text(" Add Device Profile ") | bold | center,
                separator(),
                text(" Detected hardware (via daemon):"),
                (st.detected_labels.empty()
                     ? text(" (daemon offline or no devices detected)") | dim | size(HEIGHT, EQUAL, 5)
                     : detected_menu->Render() | vscroll_indicator | frame | size(HEIGHT, EQUAL, 6)),
                btn_add_detected->Render(),
                separator(),
                text(" Or match by name substring:"),
                input_custom_dev->Render(),
                hbox({btn_add_custom->Render(), filler(), btn_dev_cancel->Render()}),
            }) | border | clear_under | size(WIDTH, GREATER_THAN, 64) | center;
            return dbox({base, modal_box});
        }

        if (st.modal == ModalKind::Monitor) {
            Elements lines;
            {
                std::scoped_lock lk(st.monitor_mu);
                if (st.monitor_lines.empty()) {
                    lines.push_back(text(" Waiting for input events on grabbed devices...") | dim);
                } else {
                    for (const auto& l : st.monitor_lines) {
                        lines.push_back(text(l));
                    }
                }
            }
            auto modal_box = vbox({
                text(" Live Event Monitor ") | bold | center,
                separator(),
                vbox(std::move(lines)) | yflex | size(HEIGHT, EQUAL, 18),
                separator(),
                hbox({filler(), btn_close_monitor->Render()}),
            }) | border | clear_under | size(WIDTH, GREATER_THAN, 74) | center;
            return dbox({base, modal_box});
        }

        return base;
    });

    auto with_keys = CatchEvent(renderer, [&](Event ev) {
        if (st.modal != ModalKind::None) {
            if (ev == Event::Escape) {
                stream.stop();
                st.capturing = false;
                st.modal = ModalKind::None;
                return true;
            }
            return false;
        }

        if (ev == Event::Character('q')) {
            screen.Exit();
            return true;
        }
        if (ev == Event::Character('a')) {
            open_add_mapping();
            return true;
        }
        if (ev == Event::Character('e')) {
            open_edit_mapping();
            return true;
        }
        if (ev == Event::Character('d')) {
            delete_mapping();
            return true;
        }
        if (ev == Event::Character('s')) {
            save_and_reload();
            return true;
        }
        if (ev == Event::Character('p')) {
            toggle_pause();
            return true;
        }
        if (ev == Event::Character('m')) {
            open_monitor();
            return true;
        }
        if (ev == Event::Character('r')) {
            refresh_daemon_state(st, client);
            st.status_banner = "Refreshed daemon status";
            return true;
        }
        return false;
    });

    screen.Loop(with_keys);
    stream.stop();
    return 0;
}

}  // namespace umr
