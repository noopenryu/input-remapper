#include "tui/tui_app.hpp"

#include "common/key_codes.hpp"
#include "tui/capture_state.hpp"
#include "tui/ipc_client.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <format>
#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <print>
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

    // Edit/Add Mapping Modal fields (main-thread-only)
    bool editing_existing{false};
    size_t edit_mapping_index{0};
    std::string form_from;
    std::string form_to;
    std::string form_desc;
    int form_from_cursor{0};
    int form_to_cursor{0};
    int form_desc_cursor{0};
    int form_mode{0};  // 0 = hold, 1 = tap
    std::string form_error;

    // Capture state (main-thread-only via screen.Post)
    CaptureRecorder capture;
    std::string capture_hint;

    // Add Device Modal fields
    int selected_detected{0};
    std::vector<std::string> detected_labels;
    std::string custom_device_name;
    int custom_dev_cursor{0};

    // Monitor Modal state (main-thread-only via screen.Post)
    uint64_t monitor_gen{0};
    std::deque<std::string> monitor_lines;
};

DeviceProfile* current_device(TuiState& st) {
    if (st.selected_device < 0 ||
        static_cast<size_t>(st.selected_device) >= st.config.devices.size()) {
        return nullptr;
    }
    return &st.config.devices[static_cast<size_t>(st.selected_device)];
}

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
    const DeviceProfile* dev = current_device(st);
    if (dev == nullptr) {
        st.selected_mapping = 0;
        return;
    }
    for (const auto& rule : dev->mappings) {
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
    if (st.detected_labels.empty()) {
        st.selected_detected = 0;
    } else if (st.selected_detected >= static_cast<int>(st.detected_labels.size())) {
        st.selected_detected = static_cast<int>(st.detected_labels.size()) - 1;
    } else if (st.selected_detected < 0) {
        st.selected_detected = 0;
    }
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
    refresh_daemon_state(st, client);
    rebuild_device_labels(st);
    rebuild_mapping_labels(st);

    using namespace ftxui;
    auto screen = ScreenInteractive::Fullscreen();
    // Declared AFTER `screen` and `st` (and `ui_closing` BEFORE `stream`) so C++
    // reverse destruction always joins any worker thread before `ui_closing`, `screen`, or `st` is destroyed.
    std::atomic<bool> ui_closing{false};
    IpcClient::StreamSession stream;

    int active_modal_idx = 0;
    auto set_modal = [&](ModalKind next) {
        st.modal = next;
        switch (next) {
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
    };

    auto stop_capture = [&] {
        st.capture.cancel();
        st.capture_hint.clear();
        stream.stop();
    };

    auto stop_monitor = [&] {
        ++st.monitor_gen;
        stream.stop();
    };

    auto request_exit = [&] {
        ui_closing.store(true, std::memory_order_release);
        stop_capture();
        stop_monitor();
        screen.Exit();
    };

    // Main panel controls
    auto device_menu = Menu(&st.device_labels, &st.selected_device);
    auto mapping_menu = Menu(&st.mapping_labels, &st.selected_mapping);

    auto open_add_mapping = [&] {
        if (current_device(st) == nullptr) {
            st.status_banner = "Add a device profile first";
            return;
        }
        stop_capture();
        st.editing_existing = false;
        st.form_from.clear();
        st.form_to.clear();
        st.form_desc.clear();
        st.form_from_cursor = 0;
        st.form_to_cursor = 0;
        st.form_desc_cursor = 0;
        st.form_mode = 0;
        st.form_error.clear();
        set_modal(ModalKind::EditMapping);
    };

    auto open_edit_mapping = [&] {
        DeviceProfile* dev = current_device(st);
        if (dev == nullptr) {
            return;
        }
        if (dev->mappings.empty() || st.selected_mapping < 0 ||
            static_cast<size_t>(st.selected_mapping) >= dev->mappings.size()) {
            return;
        }
        stop_capture();
        const auto& rule = dev->mappings[static_cast<size_t>(st.selected_mapping)];
        st.editing_existing = true;
        st.edit_mapping_index = static_cast<size_t>(st.selected_mapping);
        st.form_from = format_key_combo(rule.from);
        st.form_to = format_key_combo(rule.to);
        st.form_desc = rule.description;
        st.form_from_cursor = static_cast<int>(st.form_from.size());
        st.form_to_cursor = static_cast<int>(st.form_to.size());
        st.form_desc_cursor = static_cast<int>(st.form_desc.size());
        st.form_mode = (rule.mode == TriggerMode::Tap) ? 1 : 0;
        st.form_error.clear();
        set_modal(ModalKind::EditMapping);
    };

    auto delete_mapping = [&] {
        DeviceProfile* dev = current_device(st);
        if (dev == nullptr) {
            return;
        }
        if (dev->mappings.empty() || st.selected_mapping < 0 ||
            static_cast<size_t>(st.selected_mapping) >= dev->mappings.size()) {
            return;
        }
        dev->mappings.erase(dev->mappings.begin() + st.selected_mapping);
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
        st.custom_dev_cursor = 0;
        st.selected_detected = 0;
        set_modal(ModalKind::AddDevice);
    };

    auto toggle_device_enabled = [&] {
        DeviceProfile* dev = current_device(st);
        if (dev == nullptr) {
            return;
        }
        dev->enabled = !dev->enabled;
        st.dirty = true;
        rebuild_device_labels(st);
        st.status_banner =
            std::format("Device '{}' {}", dev->name, dev->enabled ? "enabled" : "disabled");
    };

    auto remove_device = [&] {
        DeviceProfile* dev = current_device(st);
        if (dev == nullptr) {
            return;
        }
        auto name = dev->name;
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
        stop_capture();
        const uint64_t gen = ++st.monitor_gen;
        st.monitor_lines.clear();

        auto res = stream.start_monitor(
            opts.socket_path,
            [&st, &screen, &ui_closing, gen](const ipc::MonitorEvent& ev) {
                if (ui_closing.load(std::memory_order_acquire)) {
                    return;
                }
                screen.Post([&st, &screen, &ui_closing, gen, ev]() {
                    if (ui_closing.load(std::memory_order_acquire) ||
                        gen != st.monitor_gen || st.modal != ModalKind::Monitor) {
                        return;
                    }
                    st.monitor_lines.push_back(
                        std::format("[{}] {} -> {}", ev.device_name, ev.input_desc, ev.output_desc));
                    while (st.monitor_lines.size() > 50) {
                        st.monitor_lines.pop_front();
                    }
                    screen.PostEvent(Event::Custom);
                });
            },
            [&st, &screen, &ui_closing, gen](const std::string& err) {
                if (ui_closing.load(std::memory_order_acquire)) {
                    return;
                }
                screen.Post([&st, &screen, &ui_closing, gen, err]() {
                    if (ui_closing.load(std::memory_order_acquire) ||
                        gen != st.monitor_gen || st.modal != ModalKind::Monitor) {
                        return;
                    }
                    st.monitor_lines.push_back(std::format("! {}", err));
                    screen.PostEvent(Event::Custom);
                });
            });
        if (!res) {
            st.status_banner = res.error();
            return;
        }
        set_modal(ModalKind::Monitor);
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
    auto btn_quit = Button("Quit [q]", [&] { request_exit(); });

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

    auto make_singleline_input = [](std::string* content, const char* placeholder, int* cursor_pos) {
        InputOption opt = InputOption::Default();
        opt.multiline = false;
        opt.cursor_position = cursor_pos;
        return Input(content, placeholder, std::move(opt));
    };

    // Edit Mapping Modal controls
    std::vector<std::string> mode_entries{"Hold", "Tap"};
    auto input_from = make_singleline_input(
        &st.form_from, "e.g. BTN_SIDE or KEY_LEFTALT + KEY_H", &st.form_from_cursor);
    auto input_to = make_singleline_input(
        &st.form_to, "e.g. KEY_LEFTCTRL + KEY_C", &st.form_to_cursor);
    auto input_desc = make_singleline_input(
        &st.form_desc, "Optional description", &st.form_desc_cursor);
    auto mode_toggle = Radiobox(&mode_entries, &st.form_mode);

    auto start_capture = [&](bool for_to) {
        if (!st.daemon_connected) {
            st.form_error = "Daemon offline: type key names manually (e.g. BTN_SIDE)";
            return;
        }
        st.form_error.clear();
        const uint64_t gen = st.capture.begin(for_to);
        st.capture_hint = "Press key or mouse button now (release to apply, Esc to cancel)...";

        auto res = stream.start_capture(
            opts.socket_path,
            [&st, &screen, &stream, &ui_closing, gen](const ipc::CaptureEvent& ev) {
                if (ui_closing.load(std::memory_order_acquire)) {
                    return;
                }
                screen.Post([&st, &screen, &stream, &ui_closing, gen, ev]() {
                    if (ui_closing.load(std::memory_order_acquire)) {
                        return;
                    }
                    auto step = st.capture.on_event(gen, ev);
                    if (step.kind == CaptureStepKind::Updated) {
                        st.capture_hint = std::format(
                            "Captured: {} (release to confirm, Esc to cancel)", step.text);
                        screen.PostEvent(Event::Custom);
                    } else if (step.kind == CaptureStepKind::Completed) {
                        if (st.capture.target_to()) {
                            st.form_to = std::move(step.text);
                            st.form_to_cursor = static_cast<int>(st.form_to.size());
                        } else {
                            st.form_from = std::move(step.text);
                            st.form_from_cursor = static_cast<int>(st.form_from.size());
                        }
                        st.capture_hint.clear();
                        stream.stop();
                        screen.PostEvent(Event::Custom);
                    }
                });
            },
            [&st, &screen, &ui_closing, gen](const std::string& err) {
                if (ui_closing.load(std::memory_order_acquire)) {
                    return;
                }
                screen.Post([&st, &screen, &ui_closing, gen, err]() {
                    if (ui_closing.load(std::memory_order_acquire) ||
                        gen != st.capture.generation() || !st.capture.active()) {
                        return;
                    }
                    st.capture.cancel();
                    st.capture_hint.clear();
                    st.form_error = err;
                    screen.PostEvent(Event::Custom);
                });
            });
        if (!res) {
            st.capture.cancel();
            st.capture_hint.clear();
            st.form_error = res.error();
        }
    };

    auto btn_rec_from = Button("Record From", [&] { start_capture(false); });
    auto btn_rec_to = Button("Record To", [&] { start_capture(true); });
    auto btn_modal_ok = Button("Save Rule", [&] {
        DeviceProfile* dev = current_device(st);
        if (dev == nullptr) {
            stop_capture();
            set_modal(ModalKind::None);
            return;
        }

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

        auto backup = dev->mappings;
        if (st.editing_existing && st.edit_mapping_index < dev->mappings.size()) {
            dev->mappings[st.edit_mapping_index] = std::move(rule);
        } else {
            dev->mappings.push_back(std::move(rule));
        }
        if (auto valid = validate_config(st.config); !valid) {
            dev->mappings = std::move(backup);
            st.form_error = valid.error();
            return;
        }

        stop_capture();
        st.dirty = true;
        set_modal(ModalKind::None);
        rebuild_device_labels(st);
        rebuild_mapping_labels(st);
        st.status_banner = "Rule updated (press 's' to save & apply)";
    });
    auto btn_modal_cancel = Button("Cancel", [&] {
        stop_capture();
        set_modal(ModalKind::None);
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
    auto input_custom_dev = make_singleline_input(
        &st.custom_device_name, "Custom device name substring", &st.custom_dev_cursor);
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
        set_modal(ModalKind::None);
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
        set_modal(ModalKind::None);
        rebuild_device_labels(st);
        rebuild_mapping_labels(st);
        st.status_banner = "Added custom device profile";
    });
    auto btn_dev_cancel = Button("Cancel", [&] { set_modal(ModalKind::None); });

    auto add_dev_modal_container = Container::Vertical({
        detected_menu,
        btn_add_detected,
        input_custom_dev,
        Container::Horizontal({btn_add_custom, btn_dev_cancel}),
    });

    // Monitor Modal controls
    auto btn_close_monitor = Button("Close [Esc]", [&] {
        stop_monitor();
        set_modal(ModalKind::None);
    });
    auto monitor_modal_container = Container::Vertical({btn_close_monitor});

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
        if (const DeviceProfile* dev = current_device(st); dev != nullptr) {
            right_title = std::format(" Mappings: {} ", dev->name);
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
            const bool is_cap = st.capture.active();
            auto modal_box = vbox({
                text(st.editing_existing ? " Edit Mapping " : " Add Mapping ") | bold | center,
                separator(),
                hbox({text(" From: ") | size(WIDTH, EQUAL, 13), input_from->Render() | flex,
                      btn_rec_from->Render()}),
                hbox({text(" To:   ") | size(WIDTH, EQUAL, 13), input_to->Render() | flex,
                      btn_rec_to->Render()}),
                hbox({text(" Mode: ") | size(WIDTH, EQUAL, 13), mode_toggle->Render()}),
                hbox({text(" Desc: ") | size(WIDTH, EQUAL, 13), input_desc->Render() | flex}),
                is_cap ? (text(st.capture_hint) | color(Color::Yellow) | bold) : text(""),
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
            if (st.monitor_lines.empty()) {
                lines.push_back(text(" Waiting for input events on grabbed devices...") | dim);
            } else {
                for (const auto& l : st.monitor_lines) {
                    lines.push_back(text(l));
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
        if (ev == Event::Special("\x03")) {
            request_exit();
            return true;
        }

        if (st.capture.active()) {
            if (ev == Event::Custom) {
                return false;
            }
            if (ev == Event::Escape) {
                stop_capture();
                return true;
            }
            // Swallow mouse clicks and keystrokes during capture so they cannot
            // re-trigger Record/Save/Cancel buttons or type into Input fields.
            return true;
        }

        if (st.modal != ModalKind::None) {
            if (ev == Event::Escape) {
                stop_capture();
                stop_monitor();
                set_modal(ModalKind::None);
                return true;
            }
            return false;
        }

        if (ev == Event::Character('q')) {
            request_exit();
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
    ui_closing.store(true, std::memory_order_release);
    stop_capture();
    stop_monitor();
    return 0;
}

}  // namespace umr
