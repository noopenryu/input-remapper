#include "tui/tui_app.hpp"

#include "common/key_codes.hpp"
#include "tui/capture_state.hpp"
#include "tui/ipc_client.hpp"
#include "tui/tui_model.hpp"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <format>
#include <functional>
#include <termios.h>
#include <unistd.h>
#include <ftxui/component/component.hpp>
#include <ftxui/component/event.hpp>
#include <ftxui/component/screen_interactive.hpp>
#include <ftxui/dom/elements.hpp>
#include <ftxui/screen/terminal.hpp>
#include <print>
#include <string>
#include <vector>

namespace input_remapper {
namespace {

// Saved cooked-mode termios for restoring the terminal when an external fatal
// signal (kill -TERM/-HUP/-QUIT/-INT) arrives while the TUI has the terminal
// in raw/alternate-screen mode (L5/L9). Writes use only async-signal-safe calls.
termios g_saved_termios{};
std::atomic<bool> g_rescue_active{false};

void restore_terminal_and_exit(int signo) {
    if (g_rescue_active.load(std::memory_order_acquire)) {
        ::tcsetattr(STDIN_FILENO, TCSANOW, &g_saved_termios);
        static constexpr char kReset[] = "\x1b[?1049l\x1b[?25h";
        ssize_t ignored = ::write(STDOUT_FILENO, kReset, sizeof(kReset) - 1);
        (void)ignored;
    }
    _exit(128 + signo);
}

class TerminalRescueGuard {
public:
    TerminalRescueGuard() {
        if (::isatty(STDIN_FILENO) && ::tcgetattr(STDIN_FILENO, &g_saved_termios) == 0) {
            active_ = true;
            g_rescue_active.store(true, std::memory_order_release);
            struct sigaction sa {};
            sa.sa_handler = restore_terminal_and_exit;
            sigemptyset(&sa.sa_mask);
            ::sigaction(SIGTERM, &sa, &old_term_);
            ::sigaction(SIGHUP, &sa, &old_hup_);
            ::sigaction(SIGQUIT, &sa, &old_quit_);
            ::sigaction(SIGINT, &sa, &old_int_);
        }
    }

    ~TerminalRescueGuard() {
        if (active_) {
            g_rescue_active.store(false, std::memory_order_release);
            ::sigaction(SIGTERM, &old_term_, nullptr);
            ::sigaction(SIGHUP, &old_hup_, nullptr);
            ::sigaction(SIGQUIT, &old_quit_, nullptr);
            ::sigaction(SIGINT, &old_int_, nullptr);
        }
    }

    TerminalRescueGuard(const TerminalRescueGuard&) = delete;
    TerminalRescueGuard& operator=(const TerminalRescueGuard&) = delete;

private:
    bool active_{false};
    struct sigaction old_term_{};
    struct sigaction old_hup_{};
    struct sigaction old_quit_{};
    struct sigaction old_int_{};
};

enum class ActivePane {
    Devices,
    Mappings,
};

enum class StatusTone {
    Info,
    Success,
    Warning,
    Error,
};

enum class ModalKind {
    None,
    EditMapping,
    Presets,
    AddDevice,
    EditDevice,
    Confirm,
    SavePreview,
    UnsavedQuit,
    Settings,
    Monitor,
    Help,
};

enum class ConfirmAction {
    DeleteMapping,
    DeleteDevice,
    TogglePause,
    RevertChanges,
};

enum class BtnTone {
    Primary,
    Secondary,
    Danger,
};

struct TuiUiState {
    TuiModel model;
    std::string config_path;
    // Disk stamp of the config file as last loaded/saved by us; a mismatch
    // at save time means external edits would be silently overwritten (M28).
    std::filesystem::file_time_type config_disk_stamp{};
    bool config_stamp_valid{false};
    ActivePane active_pane{ActivePane::Devices};

    std::string status_text{"Ready"};
    StatusTone status_tone{StatusTone::Info};

    bool daemon_connected{false};
    ipc::DaemonStatus daemon_status;
    std::vector<ipc::DeviceInfo> detected_devices;

    // UI-owned selection indices bound to the pane menus; committed into the
    // model (TuiModel::set_selected_*) at defined points so device-change
    // detection in the model actually fires (menu mutation alone bypassed it).
    int selected_device_ui{0};
    int selected_mapping_ui{0};
    bool daemon_reload_pending{false};

    std::vector<std::string> device_labels;
    std::vector<std::string> mapping_labels;
    std::vector<std::string> detected_labels;
    std::vector<std::string> preset_labels;

    ftxui::Box devices_box;
    ftxui::Box mappings_box;

    ModalKind modal{ModalKind::None};

    // Edit/Add Mapping Modal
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

    // Presets Modal
    int selected_preset{0};

    // Add / Edit Device Modal
    int selected_detected{0};
    bool editing_device{false};
    size_t edit_device_index{0};
    bool dev_form_enabled{true};
    std::string dev_form_name;
    std::string dev_form_vid;
    std::string dev_form_pid;
    int dev_name_cursor{0};
    int dev_vid_cursor{0};
    int dev_pid_cursor{0};
    std::string dev_form_error;

    // Confirm Modal
    ModalKind confirm_return_to{ModalKind::None};
    ConfirmAction confirm_action{ConfirmAction::DeleteMapping};
    std::string confirm_title;
    std::vector<std::string> confirm_lines;
    std::string confirm_ok_label{"Confirm"};
    BtnTone confirm_ok_tone{BtnTone::Danger};
    int confirm_btn_idx{0};

    // Save Preview / Unsaved Quit
    std::string save_modal_error;
    int save_btn_idx{0};
    int unsaved_btn_idx{0};

    // Settings Modal
    std::string settings_timeout_str;
    int settings_timeout_cursor{0};
    bool settings_wayland_only{true};
    std::string settings_error;

    // Capture state (main-thread-only via screen.Post)
    CaptureRecorder capture;
    std::string capture_hint;

    // Monitor Modal state (main-thread-only via screen.Post)
    uint64_t monitor_gen{0};
    bool monitor_frozen{false};
    std::string monitor_freeze_label{"Pause Display"};
    std::deque<std::string> monitor_lines;
};

bool refresh_disk_stamp(TuiUiState& st) {
    std::error_code ec;
    auto t = std::filesystem::last_write_time(st.config_path, ec);
    if (ec) {
        st.config_stamp_valid = false;
        return false;
    }
    st.config_disk_stamp = t;
    st.config_stamp_valid = true;
    return true;
}

bool disk_changed_externally(const TuiUiState& st) {
    std::error_code ec;
    if (!st.config_stamp_valid) {
        // If the config didn't exist when loaded, external creation counts as a change (M3).
        return std::filesystem::exists(st.config_path, ec);
    }
    auto t = std::filesystem::last_write_time(st.config_path, ec);
    if (ec) {
        return true;  // file disappeared since load
    }
    return t != st.config_disk_stamp;
}

// FTXUI input cursors are positioned by codepoint, not byte (L10): a
// multibyte device name/description would otherwise misplace the cursor.
int utf8_cursor_end(std::string_view sv) {
    int count = 0;
    for (unsigned char c : sv) {
        if ((c & 0xC0) != 0x80) ++count;
    }
    return count;
}

void set_status(TuiUiState& st, StatusTone tone, std::string msg) {
    st.status_tone = tone;
    st.status_text = std::move(msg);
}

std::string truncate_pad(std::string_view sv, size_t width) {
    std::string s(sv);
    if (s.size() > width) {
        if (width > 3) {
            s.resize(width - 3);
            s += "...";
        } else {
            s.resize(width);
        }
    }
    if (s.size() < width) {
        s.append(width - s.size(), ' ');
    }
    return s;
}

void rebuild_device_labels(TuiUiState& st) {
    st.device_labels.clear();
    const auto& devices = st.model.config().devices;
    for (const auto& dev : devices) {
        std::string hw_icon = "·";
        if (st.daemon_connected) {
            switch (device_hardware_status(dev, st.daemon_connected, st.detected_devices)) {
                case DeviceHardwareStatus::Grabbed:
                    hw_icon = "●";
                    break;
                case DeviceHardwareStatus::Connected:
                    hw_icon = "◐";
                    break;
                case DeviceHardwareStatus::Unplugged:
                    hw_icon = "○";
                    break;
                case DeviceHardwareStatus::Offline:
                    hw_icon = "·";
                    break;
            }
        }
        std::string state_badge = dev.enabled ? "ON " : "OFF";
        std::string name = device_display_name(dev);
        st.device_labels.push_back(
            std::format("{} [{}] {} ({})", hw_icon, state_badge, name, dev.mappings.size()));
    }
    st.model.clamp_selections();
}

void rebuild_mapping_labels(TuiUiState& st) {
    st.mapping_labels.clear();
    const DeviceProfile* dev = st.model.current_device();
    if (dev == nullptr) {
        st.model.clamp_selections();
        return;
    }
    for (const auto& rule : dev->mappings) {
        std::string from_str = truncate_pad(format_key_combo(rule.from), 22);
        std::string to_str = truncate_pad(format_key_combo(rule.to), 24);
        std::string mode_str = rule.mode == TriggerMode::Tap ? "TAP " : "HOLD";
        st.mapping_labels.push_back(
            std::format("{} -> {} [{}] {}", from_str, to_str, mode_str, rule.description));
    }
    st.model.clamp_selections();
}

void rebuild_detected_labels(TuiUiState& st) {
    st.detected_labels.clear();
    for (const auto& d : st.detected_devices) {
        std::string kinds;
        if (d.is_keyboard) kinds += "KBD ";
        if (d.is_mouse) kinds += "MOUSE ";
        std::string tag;
        if (auto covered = profile_covers_device(st.model.config(), d); covered) {
            tag = std::format(" [configured: {}]", *covered);
        }
        st.detected_labels.push_back(
            std::format("{} [{:04x}:{:04x}] {}{}",
                        d.name, d.vendor_id, d.product_id, kinds, tag));
    }
    if (st.detected_labels.empty()) {
        st.selected_detected = 0;
    } else {
        st.selected_detected = std::clamp(
            st.selected_detected, 0, static_cast<int>(st.detected_labels.size()) - 1);
    }
}

void refresh_daemon_state(TuiUiState& st, const IpcClient& client) {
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
    rebuild_detected_labels(st);
}

ftxui::ButtonOption make_button_option(BtnTone tone) {
    using namespace ftxui;
    ButtonOption opt = ButtonOption::Simple();
    opt.transform = [tone](const EntryState& s) {
        Element inner = text(" " + s.label + " ");
        if (s.focused) {
            Color bg = Color::Cyan;
            if (tone == BtnTone::Primary) {
                bg = Color::Green;
            } else if (tone == BtnTone::Danger) {
                bg = Color::Red;
            }
            return inner | bold | color(Color::Black) | bgcolor(bg);
        }
        if (tone == BtnTone::Primary) {
            return hbox({text("[") | color(Color::Green),
                         inner | color(Color::Green) | bold,
                         text("]") | color(Color::Green)});
        }
        if (tone == BtnTone::Danger) {
            return hbox({text("[") | color(Color::Red),
                         inner | color(Color::Red),
                         text("]") | color(Color::Red)});
        }
        return hbox({text("[") | dim, inner, text("]") | dim});
    };
    return opt;
}

ftxui::Component make_singleline_input(std::string* content,
                                       const char* placeholder,
                                       int* cursor_pos) {
    using namespace ftxui;
    InputOption opt = InputOption::Default();
    opt.multiline = false;
    opt.cursor_position = cursor_pos;
    opt.transform = [](InputState s) {
        if (s.is_placeholder) {
            s.element |= dim;
        }
        if (s.focused) {
            return hbox({text("▸ ") | color(Color::Cyan) | bold, s.element | flex});
        }
        return hbox({text("  "), s.element | flex});
    };
    return Input(content, placeholder, std::move(opt));
}

ftxui::MenuOption make_pane_menu_option(const ActivePane& active_pane,
                                        ActivePane own_pane,
                                        std::function<void()> on_change = {}) {
    using namespace ftxui;
    MenuOption opt = MenuOption::Vertical();
    opt.on_change = std::move(on_change);
    opt.entries_option.transform = [&active_pane, own_pane](const EntryState& s) {
        const bool pane_focused = (active_pane == own_pane);
        const std::string prefix = s.active ? "▸ " : "  ";
        Element row = text(prefix + s.label);
        if (s.active) {
            if (pane_focused) {
                row = row | bold | color(Color::Black) | bgcolor(Color::Cyan);
            } else {
                row = row | bold | color(Color::Cyan);
            }
        }
        return row;
    };
    return opt;
}

int modal_to_tab_index(ModalKind kind) {
    switch (kind) {
        case ModalKind::None:
            return 0;
        case ModalKind::EditMapping:
            return 1;
        case ModalKind::Presets:
            return 2;
        case ModalKind::AddDevice:
            return 3;
        case ModalKind::EditDevice:
            return 4;
        case ModalKind::Confirm:
            return 5;
        case ModalKind::SavePreview:
            return 6;
        case ModalKind::UnsavedQuit:
            return 7;
        case ModalKind::Settings:
            return 8;
        case ModalKind::Monitor:
            return 9;
        case ModalKind::Help:
            return 10;
    }
    return 0;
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
    AppConfig initial_config;
    std::string initial_status;
    StatusTone initial_tone = StatusTone::Info;

    std::error_code ec;
    if (std::filesystem::exists(opts.config_path, ec)) {
        auto loaded = load_config(opts.config_path);
        if (!loaded) {
            std::println(stderr, "Error loading '{}': {}", opts.config_path, loaded.error());
            return 1;
        }
        initial_config = std::move(*loaded);
        initial_status = std::format("Loaded '{}'", opts.config_path);
    } else {
        initial_status =
            std::format("New config (will create '{}' on save)", opts.config_path);
    }

    if (!::isatty(STDIN_FILENO) || !::isatty(STDOUT_FILENO)) {
        std::println(stderr, "Error: the TUI requires a TTY on stdin/stdout.");
        return 1;
    }

    if (initial_config.wayland_only && !opts.ignore_wayland_check && !is_wayland_session()) {
        std::println(stderr,
                     "input-remapper is configured for Wayland only (WAYLAND_DISPLAY / "
                     "XDG_SESSION_TYPE=wayland not detected). Pass --ignore-wayland-check to override.");
        return 1;
    }

    TuiUiState st;
    st.model = TuiModel(std::move(initial_config));
    st.config_path = opts.config_path;
    refresh_disk_stamp(st);
    st.status_text = std::move(initial_status);
    st.status_tone = initial_tone;

    for (const auto& preset : common_mapping_presets()) {
        st.preset_labels.push_back(
            std::format("{:<28} ({} -> {} [{}])",
                        preset.title, preset.from, preset.to,
                        trigger_mode_to_string(preset.mode)));
    }

    IpcClient client(opts.socket_path);
    refresh_daemon_state(st, client);
    rebuild_device_labels(st);
    rebuild_mapping_labels(st);

    using namespace ftxui;
    TerminalRescueGuard terminal_rescue;
    auto screen = ScreenInteractive::Fullscreen();
    // Declared AFTER `screen` and `st` (and `ui_closing` BEFORE `stream`) so C++
    // reverse destruction always joins any worker thread before `ui_closing`, `screen`, or `st` is destroyed.
    std::atomic<bool> ui_closing{false};
    IpcClient::StreamSession stream;

    int active_modal_idx = 0;
    auto set_modal = [&](ModalKind next) {
        st.modal = next;
        active_modal_idx = modal_to_tab_index(next);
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

    auto sync_labels = [&] {
        rebuild_device_labels(st);
        rebuild_mapping_labels(st);
        rebuild_detected_labels(st);
        st.selected_device_ui = st.model.selected_device();
        st.selected_mapping_ui = st.model.selected_mapping();
    };

    // Main two-pane lists ONLY (no inline action buttons in arrow-key tree)
    int main_pane_focus_idx = 0;

    // Commit UI-owned indices into the model. Because the menus no longer bind
    // to the model's fields, set_selected_device() sees the real transition
    // and resets the mapping selection on a device change.
    auto commit_device_selection = [&] {
        st.model.set_selected_device(st.selected_device_ui);
        st.selected_device_ui = st.model.selected_device();
        rebuild_mapping_labels(st);
        st.selected_mapping_ui = st.model.selected_mapping();
    };
    auto commit_mapping_selection = [&] {
        st.model.set_selected_mapping(st.selected_mapping_ui);
        st.selected_mapping_ui = st.model.selected_mapping();
    };

    auto dev_menu_opt = make_pane_menu_option(st.active_pane, ActivePane::Devices,
                                              [&] { commit_device_selection(); });
    dev_menu_opt.entries = &st.device_labels;
    dev_menu_opt.selected = &st.selected_device_ui;
    auto device_menu = Menu(std::move(dev_menu_opt));

    auto map_menu_opt = make_pane_menu_option(st.active_pane, ActivePane::Mappings);
    map_menu_opt.entries = &st.mapping_labels;
    map_menu_opt.selected = &st.selected_mapping_ui;
    auto mapping_menu = Menu(std::move(map_menu_opt));

    auto main_container =
        Container::Horizontal({device_menu, mapping_menu}, &main_pane_focus_idx);

    auto switch_pane = [&](ActivePane target) {
        st.active_pane = target;
        main_pane_focus_idx = (target == ActivePane::Devices) ? 0 : 1;
        if (target == ActivePane::Devices) {
            device_menu->TakeFocus();
        } else {
            mapping_menu->TakeFocus();
        }
    };

    // --- Edit / Add Mapping Modal controls ---
    std::vector<std::string> mode_entries{"Hold (keep key held)", "Tap (instant press+release)"};
    auto input_from = make_singleline_input(
        &st.form_from, "e.g. BTN_SIDE or KEY_LEFTALT + KEY_H", &st.form_from_cursor);
    auto input_to = make_singleline_input(
        &st.form_to, "e.g. KEY_LEFTCTRL + KEY_C", &st.form_to_cursor);
    auto input_desc = make_singleline_input(
        &st.form_desc, "Optional description (e.g. Browser Back)", &st.form_desc_cursor);
    auto mode_toggle = Toggle(&mode_entries, &st.form_mode);

    auto start_capture = [&](bool for_to) {
        if (!st.daemon_connected) {
            st.form_error = "Daemon offline: type key names manually (e.g. BTN_SIDE, CTRL + C)";
            return;
        }
        st.form_error.clear();
        const uint64_t gen = st.capture.begin(for_to);
        st.capture_hint =
            "Press key or mouse button now (release to apply, Esc to cancel)...";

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
                            st.form_to_cursor = utf8_cursor_end(st.form_to);
                        } else {
                            st.form_from = std::move(step.text);
                            st.form_from_cursor = utf8_cursor_end(st.form_from);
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

    auto btn_rec_from = Button("Record [F2]", [&] { start_capture(false); },
                               make_button_option(BtnTone::Secondary));
    auto btn_rec_to = Button("Record [F3]", [&] { start_capture(true); },
                             make_button_option(BtnTone::Secondary));

    auto btn_map_save = Button(
        "Save Rule",
        [&] {
            const DeviceProfile* dev = st.model.current_device();
            if (dev == nullptr) {
                stop_capture();
                set_modal(ModalKind::None);
                return;
            }
            std::optional<size_t> edit_idx =
                st.editing_existing ? std::optional<size_t>(st.edit_mapping_index) : std::nullopt;
            auto val = validate_mapping_draft(st.form_from, st.form_to, dev, edit_idx);
            if (!val.from.valid) {
                st.form_error = std::format("Trigger ('From'): {}", val.from.message);
                return;
            }
            if (!val.to.valid) {
                st.form_error = std::format("Action ('To'): {}", val.to.message);
                return;
            }
            if (val.duplicate_trigger) {
                st.form_error = val.duplicate_error;
                return;
            }

            MappingRule rule;
            rule.from = std::move(val.from.codes);
            rule.to = std::move(val.to.codes);
            rule.mode = (st.form_mode == 1) ? TriggerMode::Tap : TriggerMode::Hold;
            rule.description = st.form_desc;

            const size_t dev_idx = static_cast<size_t>(st.model.selected_device());
            auto res = st.editing_existing
                           ? st.model.update_mapping(dev_idx, st.edit_mapping_index, std::move(rule))
                           : st.model.add_mapping(dev_idx, std::move(rule));
            if (!res) {
                st.form_error = res.error();
                return;
            }

            stop_capture();
            set_modal(ModalKind::None);
            sync_labels();
            set_status(st, StatusTone::Success, *res);
        },
        make_button_option(BtnTone::Primary));

    auto btn_open_presets = Button(
        "Presets...",
        [&] {
            stop_capture();
            st.selected_preset = 0;
            set_modal(ModalKind::Presets);
        },
        make_button_option(BtnTone::Secondary));

    auto btn_map_cancel = Button(
        "Cancel [Esc]",
        [&] {
            stop_capture();
            set_modal(ModalKind::None);
        },
        make_button_option(BtnTone::Secondary));

    auto edit_mapping_container = Container::Vertical({
        Container::Horizontal({input_from, btn_rec_from}),
        Container::Horizontal({input_to, btn_rec_to}),
        mode_toggle,
        input_desc,
        Container::Horizontal({btn_map_save, btn_open_presets, btn_map_cancel}),
    });

    // --- Presets Modal controls ---
    auto preset_menu = Menu(&st.preset_labels, &st.selected_preset);
    auto apply_selected_preset = [&] {
        auto presets = common_mapping_presets();
        if (st.selected_preset < 0 ||
            static_cast<size_t>(st.selected_preset) >= presets.size()) {
            return;
        }
        const auto& p = presets[static_cast<size_t>(st.selected_preset)];
        st.form_from = std::string(p.from);
        st.form_to = std::string(p.to);
        st.form_desc = std::string(p.description);
        st.form_from_cursor = utf8_cursor_end(st.form_from);
        st.form_to_cursor = utf8_cursor_end(st.form_to);
        st.form_desc_cursor = utf8_cursor_end(st.form_desc);
        st.form_mode = (p.mode == TriggerMode::Tap) ? 1 : 0;
        st.form_error.clear();
        set_modal(ModalKind::EditMapping);
        input_from->TakeFocus();
    };
    auto btn_preset_apply = Button("Apply Preset", apply_selected_preset,
                                   make_button_option(BtnTone::Primary));
    auto btn_preset_back = Button("Back [Esc]",
                                  [&] {
                                      set_modal(ModalKind::EditMapping);
                                      input_from->TakeFocus();
                                  },
                                  make_button_option(BtnTone::Secondary));
    auto presets_container = Container::Vertical({
        preset_menu,
        Container::Horizontal({btn_preset_apply, btn_preset_back}),
    });

    // --- Add Device Modal controls ---
    auto detected_menu = Menu(&st.detected_labels, &st.selected_detected);
    auto input_add_dev_name = make_singleline_input(
        &st.dev_form_name, "Name substring (e.g. Logitech MX Master)", &st.dev_name_cursor);
    auto input_add_dev_vid = make_singleline_input(
        &st.dev_form_vid, "Optional hex/dec (e.g. 0x046d)", &st.dev_vid_cursor);
    auto input_add_dev_pid = make_singleline_input(
        &st.dev_form_pid, "Optional hex/dec (e.g. 0xb034)", &st.dev_pid_cursor);

    auto btn_add_detected = Button(
        "Add Selected Hardware",
        [&] {
            if (st.detected_devices.empty() || st.selected_detected < 0 ||
                st.selected_detected >= static_cast<int>(st.detected_devices.size())) {
                st.dev_form_error = "No detected hardware selected";
                return;
            }
            const auto& picked = st.detected_devices[static_cast<size_t>(st.selected_detected)];
            DeviceProfile prof;
            prof.name = picked.name;
            prof.vendor_id = picked.vendor_id;
            prof.product_id = picked.product_id;
            prof.enabled = true;
            auto res = st.model.add_device(std::move(prof));
            if (!res) {
                st.dev_form_error = res.error();
                return;
            }
            set_modal(ModalKind::None);
            sync_labels();
            set_status(st, StatusTone::Success, *res);
        },
        make_button_option(BtnTone::Primary));

    auto btn_add_custom = Button(
        "Add Custom Profile",
        [&] {
            auto val = validate_device_draft(st.dev_form_name, st.dev_form_vid, st.dev_form_pid);
            if (!val.valid) {
                st.dev_form_error = val.error;
                return;
            }
            DeviceProfile prof;
            prof.name = val.name;
            prof.vendor_id = val.vendor_id;
            prof.product_id = val.product_id;
            prof.enabled = true;
            auto res = st.model.add_device(std::move(prof));
            if (!res) {
                st.dev_form_error = res.error();
                return;
            }
            set_modal(ModalKind::None);
            sync_labels();
            set_status(st, StatusTone::Success, *res);
        },
        make_button_option(BtnTone::Primary));

    auto btn_add_dev_cancel = Button("Cancel [Esc]", [&] { set_modal(ModalKind::None); },
                                     make_button_option(BtnTone::Secondary));

    auto add_device_container = Container::Vertical({
        detected_menu,
        btn_add_detected,
        input_add_dev_name,
        input_add_dev_vid,
        input_add_dev_pid,
        Container::Horizontal({btn_add_custom, btn_add_dev_cancel}),
    });

    // --- Edit Device Modal controls ---
    auto chk_dev_enabled = Checkbox("Enable remapping for this device profile", &st.dev_form_enabled);
    auto input_edit_dev_name = make_singleline_input(
        &st.dev_form_name, "Device name substring", &st.dev_name_cursor);
    auto input_edit_dev_vid = make_singleline_input(
        &st.dev_form_vid, "Optional hex/dec (blank = any)", &st.dev_vid_cursor);
    auto input_edit_dev_pid = make_singleline_input(
        &st.dev_form_pid, "Optional hex/dec (blank = any)", &st.dev_pid_cursor);

    auto btn_edit_dev_save = Button(
        "Save Device",
        [&] {
            const DeviceProfile* cur = st.model.current_device();
            if (cur == nullptr || st.edit_device_index >= st.model.config().devices.size()) {
                set_modal(ModalKind::None);
                return;
            }
            auto val = validate_device_draft(st.dev_form_name, st.dev_form_vid, st.dev_form_pid);
            if (!val.valid) {
                st.dev_form_error = val.error;
                return;
            }
            DeviceProfile updated = st.model.config().devices[st.edit_device_index];
            updated.name = val.name;
            updated.vendor_id = val.vendor_id;
            updated.product_id = val.product_id;
            updated.enabled = st.dev_form_enabled;

            auto res = st.model.update_device(st.edit_device_index, std::move(updated));
            if (!res) {
                st.dev_form_error = res.error();
                return;
            }
            set_modal(ModalKind::None);
            sync_labels();
            set_status(st, StatusTone::Success, *res);
        },
        make_button_option(BtnTone::Primary));
    auto btn_edit_dev_cancel = Button("Cancel [Esc]", [&] { set_modal(ModalKind::None); },
                                      make_button_option(BtnTone::Secondary));

    auto edit_device_container = Container::Vertical({
        chk_dev_enabled,
        input_edit_dev_name,
        input_edit_dev_vid,
        input_edit_dev_pid,
        Container::Horizontal({btn_edit_dev_save, btn_edit_dev_cancel}),
    });

    // --- Shared Save & Apply helper ---
    auto perform_save_and_reload = [&]() -> bool {
        if (disk_changed_externally(st)) {
            st.save_modal_error =
                "Config file changed on disk since it was loaded; refusing to "
                "overwrite external edits. Press 'r' (with no unsaved changes) "
                "to reload it, or revert your changes.";
            set_status(st, StatusTone::Error, st.save_modal_error);
            return false;
        }
        if (auto saved = save_config_atomic(st.config_path, st.model.config()); !saved) {
            st.save_modal_error = std::format("Save failed: {}", saved.error());
            set_status(st, StatusTone::Error, st.save_modal_error);
            return false;
        }
        refresh_disk_stamp(st);
        st.model.mark_saved();
        // Recheck connectivity now (M28): a cached "offline" from startup
        // must not skip the reload if the daemon started in the meantime.
        refresh_daemon_state(st, client);
        if (st.daemon_connected) {
            auto canonical_or_abs = [](const std::string& p) -> std::filesystem::path {
                std::error_code cec;
                auto c = std::filesystem::weakly_canonical(p, cec);
                if (!cec) return c;
                cec.clear();
                auto a = std::filesystem::absolute(p, cec);
                return cec ? std::filesystem::path(p).lexically_normal() : a.lexically_normal();
            };
            const bool same_path_as_daemon =
                canonical_or_abs(st.config_path) ==
                canonical_or_abs(st.daemon_status.config_path);
            if (!same_path_as_daemon) {
                st.daemon_reload_pending = true;
                st.save_modal_error = std::format(
                    "File saved, but the daemon uses a different config path ('{}'); "
                    "reload skipped.",
                    st.daemon_status.config_path);
                set_status(st, StatusTone::Warning, st.save_modal_error);
                sync_labels();
                return false;
            }
            if (auto rel = client.reload(""); !rel) {
                // File is saved (model is clean vs disk) but the daemon is
                // still running the old config; track that divergence apart
                // from is_dirty() so it stays visible after the modal closes.
                st.daemon_reload_pending = true;
                st.save_modal_error =
                    std::format("File saved, but daemon reload failed: {}", rel.error());
                set_status(st, StatusTone::Warning, st.save_modal_error);
                sync_labels();
                return false;
            }
            st.daemon_reload_pending = false;
            refresh_daemon_state(st, client);
            sync_labels();
            set_status(st, StatusTone::Success, "Saved config and reloaded daemon");
        } else {
            // No daemon to be stale; it will load this file when it starts.
            st.daemon_reload_pending = false;
            sync_labels();
            set_status(st, StatusTone::Success,
                       std::format("Saved '{}' (daemon offline)", st.config_path));
        }
        st.save_modal_error.clear();
        return true;
    };

    // --- Confirm Modal controls (Cancel ALWAYS index 0 & default focused) ---
    // Assigned after the Save/Settings controls exist so cancelling a confirm
    // opened from those modals can return focus to them (see below).
    std::function<void()> confirm_cancel_action;
    auto btn_confirm_cancel = Button(
        "Cancel [Esc]",
        [&] {
            if (confirm_cancel_action) {
                confirm_cancel_action();
            } else {
                set_modal(ModalKind::None);
            }
        },
        make_button_option(BtnTone::Secondary));

    ButtonOption confirm_ok_opt = ButtonOption::Simple();
    confirm_ok_opt.transform = [&](const EntryState& s) {
        Element inner = text(" " + st.confirm_ok_label + " ");
        if (s.focused) {
            Color bg = (st.confirm_ok_tone == BtnTone::Danger) ? Color::Red : Color::Green;
            return inner | bold | color(Color::Black) | bgcolor(bg);
        }
        Color fg = (st.confirm_ok_tone == BtnTone::Danger) ? Color::Red : Color::Green;
        return hbox({text("[") | color(fg), inner | color(fg) | bold, text("]") | color(fg)});
    };
    auto btn_confirm_ok = Button(
        "Confirm",
        [&] {
            st.confirm_return_to = ModalKind::None;
            switch (st.confirm_action) {
                case ConfirmAction::DeleteMapping: {
                    size_t dev_idx = static_cast<size_t>(st.model.selected_device());
                    size_t map_idx = static_cast<size_t>(st.model.selected_mapping());
                    auto res = st.model.delete_mapping(dev_idx, map_idx);
                    set_modal(ModalKind::None);
                    sync_labels();
                    if (res) {
                        set_status(st, StatusTone::Warning, *res);
                    } else {
                        set_status(st, StatusTone::Error, res.error());
                    }
                    break;
                }
                case ConfirmAction::DeleteDevice: {
                    size_t dev_idx = static_cast<size_t>(st.model.selected_device());
                    auto res = st.model.delete_device(dev_idx);
                    set_modal(ModalKind::None);
                    sync_labels();
                    if (res) {
                        set_status(st, StatusTone::Warning, *res);
                    } else {
                        set_status(st, StatusTone::Error, res.error());
                    }
                    break;
                }
                case ConfirmAction::TogglePause: {
                    set_modal(ModalKind::None);
                    if (!st.daemon_connected) {
                        set_status(st, StatusTone::Error, "Daemon offline");
                        break;
                    }
                    bool next_paused = !st.daemon_status.paused;
                    if (auto res = client.set_paused(next_paused); !res) {
                        set_status(st, StatusTone::Error,
                                   std::format("Pause toggle failed: {}", res.error()));
                        break;
                    }
                    refresh_daemon_state(st, client);
                    sync_labels();
                    set_status(st, next_paused ? StatusTone::Warning : StatusTone::Success,
                               next_paused ? "Remapping PAUSED (pass-through active)"
                                           : "Remapping RESUMED");
                    break;
                }
                case ConfirmAction::RevertChanges: {
                    auto res = st.model.revert_to_saved();
                    set_modal(ModalKind::None);
                    sync_labels();
                    if (res) {
                        set_status(st, StatusTone::Warning, *res);
                    } else {
                        set_status(st, StatusTone::Error, res.error());
                    }
                    break;
                }
            }
        },
        std::move(confirm_ok_opt));

    auto confirm_container =
        Container::Horizontal({btn_confirm_cancel, btn_confirm_ok}, &st.confirm_btn_idx);

    auto open_confirm = [&](ConfirmAction action, ModalKind return_to = ModalKind::None) {
        st.confirm_action = action;
        st.confirm_lines.clear();
        switch (action) {
            case ConfirmAction::DeleteMapping: {
                const DeviceProfile* dev = st.model.current_device();
                const MappingRule* rule = st.model.current_mapping();
                if (dev == nullptr || rule == nullptr) {
                    set_status(st, StatusTone::Info, "No mapping selected");
                    return;
                }
                st.confirm_title = " Confirm Delete Mapping ";
                st.confirm_ok_label = "Delete Rule";
                st.confirm_ok_tone = BtnTone::Danger;
                st.confirm_lines.push_back(
                    std::format("Device:  {}", device_display_name(*dev)));
                st.confirm_lines.push_back(
                    std::format("Rule:    {} -> {} [{}]",
                                format_key_combo(rule->from),
                                format_key_combo(rule->to),
                                trigger_mode_to_string(rule->mode)));
                if (!rule->description.empty()) {
                    st.confirm_lines.push_back(std::format("Desc:    {}", rule->description));
                }
                st.confirm_lines.push_back("You can restore this afterward with Undo ('u').");
                break;
            }
            case ConfirmAction::DeleteDevice: {
                const DeviceProfile* dev = st.model.current_device();
                if (dev == nullptr) {
                    set_status(st, StatusTone::Info, "No device selected");
                    return;
                }
                st.confirm_title = " Confirm Delete Device Profile ";
                st.confirm_ok_label = "Delete Profile";
                st.confirm_ok_tone = BtnTone::Danger;
                st.confirm_lines.push_back(
                    std::format("Profile: {} ({})",
                                device_display_name(*dev), format_device_id_pair(*dev)));
                st.confirm_lines.push_back(
                    std::format("Rules:   {} mapping rule{} will be removed",
                                dev->mappings.size(), dev->mappings.size() == 1 ? "" : "s"));
                st.confirm_lines.push_back("You can restore this afterward with Undo ('u').");
                break;
            }
            case ConfirmAction::TogglePause: {
                if (!st.daemon_connected) {
                    set_status(st, StatusTone::Warning, "Cannot pause/resume: daemon is offline");
                    return;
                }
                const bool will_pause = !st.daemon_status.paused;
                st.confirm_title = will_pause ? " Confirm Pause Remapping " : " Confirm Resume Remapping ";
                st.confirm_ok_label = will_pause ? "Pause Daemon" : "Resume Daemon";
                st.confirm_ok_tone = will_pause ? BtnTone::Danger : BtnTone::Primary;
                st.confirm_lines.push_back(
                    will_pause
                        ? "All grabbed devices will temporarily pass through raw events."
                        : "Configured remapping rules will become active immediately.");
                break;
            }
            case ConfirmAction::RevertChanges: {
                if (!st.model.is_dirty()) {
                    set_status(st, StatusTone::Info, "No unsaved changes to revert");
                    return;
                }
                auto diff = st.model.compute_diff();
                st.confirm_title = " Confirm Revert Unsaved Changes ";
                st.confirm_ok_label = "Revert All";
                st.confirm_ok_tone = BtnTone::Danger;
                st.confirm_lines.push_back(
                    std::format("Discard {} unsaved change{} (+{} ~{} -{}) and restore disk state?",
                                diff.total(), diff.total() == 1 ? "" : "s",
                                diff.added, diff.modified, diff.removed));
                st.confirm_lines.push_back("You can still undo the revert with 'u'.");
                break;
            }
        }
        st.confirm_btn_idx = 0;  // Always default to Cancel!
        st.confirm_return_to = return_to;
        set_modal(ModalKind::Confirm);
        btn_confirm_cancel->TakeFocus();
    };

    // --- Save Preview Modal controls ---
    auto btn_save_confirm = Button(
        "Save & Apply",
        [&] {
            if (perform_save_and_reload()) {
                set_modal(ModalKind::None);
            }
        },
        make_button_option(BtnTone::Primary));
    auto btn_save_revert = Button(
        "Revert All...",
        [&] { open_confirm(ConfirmAction::RevertChanges, ModalKind::SavePreview); },
        make_button_option(BtnTone::Danger));
    auto btn_save_cancel = Button("Cancel [Esc]", [&] { set_modal(ModalKind::None); },
                                  make_button_option(BtnTone::Secondary));
    auto save_preview_container =
        Container::Horizontal({btn_save_confirm, btn_save_revert, btn_save_cancel}, &st.save_btn_idx);

    // --- Unsaved Quit Modal controls (Cancel ALWAYS index 0 & default focused) ---
    auto btn_quit_cancel = Button("Cancel [Esc]", [&] { set_modal(ModalKind::None); },
                                  make_button_option(BtnTone::Secondary));
    auto btn_quit_save = Button(
        "Save & Quit",
        [&] {
            if (perform_save_and_reload()) {
                request_exit();
            }
        },
        make_button_option(BtnTone::Primary));
    auto btn_quit_discard = Button("Discard & Quit", [&] { request_exit(); },
                                   make_button_option(BtnTone::Danger));
    auto unsaved_quit_container = Container::Horizontal(
        {btn_quit_cancel, btn_quit_save, btn_quit_discard}, &st.unsaved_btn_idx);

    // --- Global Settings Modal controls ---
    auto input_grab_timeout = make_singleline_input(
        &st.settings_timeout_str, "0..10000 ms (default 500)", &st.settings_timeout_cursor);
    auto chk_wayland_only =
        Checkbox("Enforce Wayland session check on TUI startup (wayland_only)",
                 &st.settings_wayland_only);
    auto btn_settings_save = Button(
        "Apply Settings",
        [&] {
            auto parsed = validate_settings_draft(st.settings_timeout_str);
            if (!parsed) {
                st.settings_error = parsed.error();
                return;
            }
            auto res = st.model.update_settings(*parsed, st.settings_wayland_only);
            if (!res) {
                st.settings_error = res.error();
                return;
            }
            set_modal(ModalKind::None);
            set_status(st, StatusTone::Success, *res);
        },
        make_button_option(BtnTone::Primary));
    auto btn_settings_revert = Button(
        "Revert Unsaved...",
        [&] { open_confirm(ConfirmAction::RevertChanges, ModalKind::Settings); },
        make_button_option(BtnTone::Danger));
    auto btn_settings_cancel = Button("Cancel [Esc]", [&] { set_modal(ModalKind::None); },
                                      make_button_option(BtnTone::Secondary));
    auto settings_container = Container::Vertical({
        input_grab_timeout,
        chk_wayland_only,
        Container::Horizontal({btn_settings_save, btn_settings_revert, btn_settings_cancel}),
    });

    confirm_cancel_action = [&] {
        ModalKind dest = st.confirm_return_to;
        st.confirm_return_to = ModalKind::None;
        set_modal(dest);
        if (dest == ModalKind::Settings) {
            input_grab_timeout->TakeFocus();
        } else if (dest == ModalKind::SavePreview) {
            btn_save_confirm->TakeFocus();
        }
    };

    // --- Monitor Modal controls ---
    auto btn_mon_freeze = Button(
        &st.monitor_freeze_label,
        [&] {
            st.monitor_frozen = !st.monitor_frozen;
            st.monitor_freeze_label = st.monitor_frozen ? "Resume Display" : "Pause Display";
        },
        make_button_option(BtnTone::Secondary));
    auto btn_mon_clear = Button(
        "Clear",
        [&] { st.monitor_lines.clear(); },
        make_button_option(BtnTone::Secondary));
    auto btn_mon_close = Button(
        "Close [Esc]",
        [&] {
            stop_monitor();
            set_modal(ModalKind::None);
        },
        make_button_option(BtnTone::Primary));
    auto monitor_container =
        Container::Horizontal({btn_mon_freeze, btn_mon_clear, btn_mon_close});

    // --- Help Modal controls ---
    auto btn_help_close = Button("Close [Esc]", [&] { set_modal(ModalKind::None); },
                                 make_button_option(BtnTone::Primary));
    auto help_container = Container::Vertical({btn_help_close});

    // --- Modal Open Helpers ---
    auto open_add_mapping = [&] {
        if (st.model.current_device() == nullptr) {
            set_status(st, StatusTone::Warning, "Add or select a device profile first");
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
        input_from->TakeFocus();
    };

    auto open_edit_mapping = [&] {
        const DeviceProfile* dev = st.model.current_device();
        const MappingRule* rule = st.model.current_mapping();
        if (dev == nullptr || rule == nullptr) {
            set_status(st, StatusTone::Info, "No mapping selected to edit");
            return;
        }
        stop_capture();
        st.editing_existing = true;
        st.edit_mapping_index = static_cast<size_t>(st.model.selected_mapping());
        st.form_from = format_key_combo(rule->from);
        st.form_to = format_key_combo(rule->to);
        st.form_desc = rule->description;
        st.form_from_cursor = utf8_cursor_end(st.form_from);
        st.form_to_cursor = utf8_cursor_end(st.form_to);
        st.form_desc_cursor = utf8_cursor_end(st.form_desc);
        st.form_mode = (rule->mode == TriggerMode::Tap) ? 1 : 0;
        st.form_error.clear();
        set_modal(ModalKind::EditMapping);
        input_from->TakeFocus();
    };

    auto open_add_device = [&] {
        refresh_daemon_state(st, client);
        st.dev_form_name.clear();
        st.dev_form_vid.clear();
        st.dev_form_pid.clear();
        st.dev_name_cursor = 0;
        st.dev_vid_cursor = 0;
        st.dev_pid_cursor = 0;
        st.dev_form_error.clear();
        st.selected_detected = 0;
        set_modal(ModalKind::AddDevice);
        if (!st.detected_labels.empty()) {
            detected_menu->TakeFocus();
        } else {
            input_add_dev_name->TakeFocus();
        }
    };

    auto open_edit_device = [&] {
        const DeviceProfile* dev = st.model.current_device();
        if (dev == nullptr) {
            set_status(st, StatusTone::Info, "No device profile selected");
            return;
        }
        st.edit_device_index = static_cast<size_t>(st.model.selected_device());
        st.dev_form_enabled = dev->enabled;
        st.dev_form_name = dev->name;
        st.dev_form_vid = dev->vendor_id ? std::format("0x{:04x}", *dev->vendor_id) : "";
        st.dev_form_pid = dev->product_id ? std::format("0x{:04x}", *dev->product_id) : "";
        st.dev_name_cursor = utf8_cursor_end(st.dev_form_name);
        st.dev_vid_cursor = utf8_cursor_end(st.dev_form_vid);
        st.dev_pid_cursor = utf8_cursor_end(st.dev_form_pid);
        st.dev_form_error.clear();
        set_modal(ModalKind::EditDevice);
        chk_dev_enabled->TakeFocus();
    };

    auto open_save_preview = [&] {
        st.save_modal_error.clear();
        st.save_btn_idx = 0;
        set_modal(ModalKind::SavePreview);
        btn_save_confirm->TakeFocus();
    };

    auto open_unsaved_quit = [&] {
        st.save_modal_error.clear();
        st.unsaved_btn_idx = 0;  // Always default to Cancel!
        set_modal(ModalKind::UnsavedQuit);
        btn_quit_cancel->TakeFocus();
    };

    auto open_settings = [&] {
        st.settings_timeout_str = std::format("{}", st.model.config().grab_timeout_ms);
        st.settings_timeout_cursor = utf8_cursor_end(st.settings_timeout_str);
        st.settings_wayland_only = st.model.config().wayland_only;
        st.settings_error.clear();
        set_modal(ModalKind::Settings);
        input_grab_timeout->TakeFocus();
    };

    auto open_monitor = [&] {
        if (!st.daemon_connected) {
            set_status(st, StatusTone::Warning, "Cannot monitor: daemon is offline");
            return;
        }
        stop_capture();
        const uint64_t gen = ++st.monitor_gen;
        st.monitor_frozen = false;
        st.monitor_freeze_label = "Pause Display";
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
                    if (!st.monitor_frozen) {
                        st.monitor_lines.push_back(
                            std::format("[{}] {} -> {}",
                                        ev.device_name, ev.input_desc, ev.output_desc));
                        while (st.monitor_lines.size() > 200) {
                            st.monitor_lines.pop_front();
                        }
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
                        gen != st.monitor_gen || st.modal != ModalKind::Monitor) {
                        return;
                    }
                    st.monitor_lines.push_back(std::format("! {}", err));
                    screen.PostEvent(Event::Custom);
                });
            });
        if (!res) {
            set_status(st, StatusTone::Error, res.error());
            return;
        }
        set_modal(ModalKind::Monitor);
        btn_mon_close->TakeFocus();
    };

    auto root_container = Container::Tab(
        {
            main_container,          // 0: None
            edit_mapping_container,  // 1: EditMapping
            presets_container,       // 2: Presets
            add_device_container,    // 3: AddDevice
            edit_device_container,   // 4: EditDevice
            confirm_container,       // 5: Confirm
            save_preview_container,  // 6: SavePreview
            unsaved_quit_container,  // 7: UnsavedQuit
            settings_container,      // 8: Settings
            monitor_container,       // 9: Monitor
            help_container,          // 10: Help
        },
        &active_modal_idx);

    auto renderer = Renderer(root_container, [&] {
        // Defensive commit backstop: if a menu changed a UI index through the
        // container rather than our CatchEvent handlers, commit it here so the
        // model never lags the rendered selection.
        if (st.selected_device_ui != st.model.selected_device()) {
            commit_device_selection();
        } else if (st.selected_mapping_ui != st.model.selected_mapping()) {
            commit_mapping_selection();
        }

        active_modal_idx = modal_to_tab_index(st.modal);

        // Responsive sizing (L16): clamp modal/pane widths to the actual
        // terminal so nothing is cropped off-screen on small terminals.
        const int term_width = std::max(ftxui::Terminal::Size().dimx, 0);
        auto fit_width = [&](int want) {
            return std::min(want, std::max(8, term_width - 2));
        };
        const int left_width = term_width < 70
                                     ? std::max(16, std::min(fit_width(36), term_width / 3))
                                     : 36;

        // --- Header ---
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

        const auto diff_summary = st.model.is_dirty() ? st.model.compute_diff() : ConfigDiff{};
        Element dirty_badge;
        if (st.daemon_reload_pending) {
            dirty_badge = text(" [⚠ reload failed] ") | color(Color::Yellow) | bold;
        } else if (st.model.is_dirty()) {
            dirty_badge = text(std::format(" [● {} unsaved] ", diff_summary.total())) |
                          color(Color::Yellow) | bold;
        } else {
            dirty_badge = text(" [✓ Saved] ") | color(Color::Green);
        }

        auto header = hbox({
            text(" input-remapper ") | bold | color(Color::Cyan),
            text("│") | dim,
            daemon_badge,
            filler(),
            text(st.config_path) | dim,
            dirty_badge,
        });

        // --- Left Pane: [1] Devices ---
        const bool dev_focused = (st.active_pane == ActivePane::Devices);
        std::string dev_title =
            std::format(" [1] Devices ({}) ", st.model.config().devices.size());
        Element dev_title_el = dev_focused ? (text(dev_title) | bold | color(Color::Cyan))
                                           : (text(dev_title) | dim);

        Element dev_body =
            st.device_labels.empty()
                ? vbox({
                      filler(),
                      text("No device profiles") | dim | center,
                      text("Press 'a' to add one") | dim | center,
                      filler(),
                  }) | flex
                : (device_menu->Render() | vscroll_indicator | frame | flex);

        auto left_panel = vbox({
                              dev_title_el,
                              separator(),
                              dev_body | reflect(st.devices_box),
                          }) |
                          borderStyled(ROUNDED, dev_focused ? Color::Cyan : Color::GrayDark) |
                          size(WIDTH, EQUAL, left_width);

        // --- Right Pane: [2] Mappings + Details Inspector ---
        const bool map_focused = (st.active_pane == ActivePane::Mappings);
        const DeviceProfile* sel_dev = st.model.current_device();
        std::string map_title =
            sel_dev != nullptr
                ? std::format(" [2] Mappings: {} ({}) ",
                              device_display_name(*sel_dev), sel_dev->mappings.size())
                : " [2] Mappings ";
        Element map_title_el = map_focused ? (text(map_title) | bold | color(Color::Cyan))
                                           : (text(map_title) | dim);

        Element map_list_el;
        if (sel_dev == nullptr) {
            map_list_el = vbox({
                              filler(),
                              text("Select or add a device profile on the left") | dim | center,
                              filler(),
                          }) |
                          flex;
        } else if (st.mapping_labels.empty()) {
            map_list_el = vbox({
                              filler(),
                              text("No mapping rules for this device") | dim | center,
                              text("Press 'a' to add a rule (or use Presets)") | dim | center,
                              filler(),
                          }) |
                          flex;
        } else {
            map_list_el = vbox({
                              text("  Trigger                -> Action                   Mode   Description") |
                                  dim,
                              separator(),
                              mapping_menu->Render() | vscroll_indicator | frame | flex,
                          }) |
                          flex;
        }

        // Context-sensitive Details Inspector
        Elements inspector_lines;
        if (st.active_pane == ActivePane::Devices) {
            inspector_lines.push_back(text(" Device Inspector ") | bold | color(Color::Cyan));
            if (sel_dev == nullptr) {
                inspector_lines.push_back(text("  No device profile selected.") | dim);
            } else {
                auto hw_matches = matched_hardware_for(*sel_dev, st.detected_devices);
                Element state_el = sel_dev->enabled
                                       ? (text("ENABLED") | color(Color::Green) | bold)
                                       : (text("DISABLED") | color(Color::Yellow) | bold);
                inspector_lines.push_back(hbox({
                    text("  Name: ") | dim,
                    text(device_display_name(*sel_dev)) | bold,
                    text("   IDs: ") | dim,
                    text(format_device_id_pair(*sel_dev)),
                    text("   Status: ") | dim,
                    state_el,
                }));
                if (!st.daemon_connected) {
                    inspector_lines.push_back(
                        text("  Hardware: Daemon offline (live match unavailable)") | dim);
                } else if (hw_matches.empty()) {
                    inspector_lines.push_back(
                        text("  Hardware: ○ No matching physical device plugged in") |
                        color(Color::GrayLight));
                } else {
                    const auto& hw = hw_matches.front();
                    std::string extra =
                        hw_matches.size() > 1
                            ? std::format(" (+{} more)", hw_matches.size() - 1)
                            : "";
                    Element hw_badge =
                        hw.grabbed ? (text("● Grabbed") | color(Color::Green) | bold)
                                   : (text("◐ Connected (not grabbed)") | color(Color::Yellow));
                    inspector_lines.push_back(hbox({
                        text("  Hardware: ") | dim,
                        hw_badge,
                        text(std::format(" — {} ({}){}", hw.name, hw.path, extra)) | dim,
                    }));
                }
                inspector_lines.push_back(
                    text("  Tip: Press Enter/'e' to edit profile or toggle Enabled.") | dim);
            }
        } else {
            inspector_lines.push_back(text(" Rule Inspector ") | bold | color(Color::Cyan));
            const MappingRule* sel_rule = st.model.current_mapping();
            if (sel_rule == nullptr) {
                inspector_lines.push_back(text("  No mapping rule selected.") | dim);
            } else {
                inspector_lines.push_back(hbox({
                    text("  From: ") | dim,
                    text(format_key_combo(sel_rule->from)) | bold,
                    text("   ->   To: ") | dim,
                    text(format_key_combo(sel_rule->to)) | bold | color(Color::Green),
                }));
                std::string mode_explain =
                    (sel_rule->mode == TriggerMode::Hold)
                        ? "HOLD: keeps output pressed while physical trigger is held"
                        : "TAP: emits an instant press + release on trigger press";
                inspector_lines.push_back(hbox({
                    text("  Mode: ") | dim,
                    text(mode_explain),
                }));
                inspector_lines.push_back(hbox({
                    text("  Desc: ") | dim,
                    text(sel_rule->description.empty() ? "(none)" : sel_rule->description),
                }));
            }
        }

        auto right_panel =
            vbox({
                map_title_el,
                separator(),
                map_list_el | reflect(st.mappings_box),
                separator(),
                vbox(std::move(inspector_lines)) | size(HEIGHT, GREATER_THAN, 4),
            }) |
            borderStyled(ROUNDED, map_focused ? Color::Cyan : Color::GrayDark) | flex;

        // --- Footer (Contextual Hints + Color Status Toast) ---
        std::string hints =
            dev_focused
                ? "[Tab/→] Mappings  [a] Add Dev  [Enter/e] Edit Dev  [Del/x] Del  [u] Undo  [s] Save  [m] Monitor  [g] Settings  [P] Pause  [?] Help  [q] Quit"
                : "[Tab/←] Devices   [a] Add Rule [Enter/e] Edit Rule [Del/x] Del  [u] Undo  [s] Save  [m] Monitor  [g] Settings  [P] Pause  [?] Help  [q] Quit";

        Color toast_color = Color::White;
        switch (st.status_tone) {
            case StatusTone::Info:
                toast_color = Color::GrayLight;
                break;
            case StatusTone::Success:
                toast_color = Color::Green;
                break;
            case StatusTone::Warning:
                toast_color = Color::Yellow;
                break;
            case StatusTone::Error:
                toast_color = Color::Red;
                break;
        }

        std::string hist_badge;
        if (st.model.can_undo() || st.model.can_redo()) {
            hist_badge = std::format("Undo:{} Redo:{} │ ",
                                     st.model.undo_depth(), st.model.redo_depth());
        }

        auto footer = vbox({
            text(" " + hints) | dim,
            separator(),
            hbox({
                text(" " + st.status_text) | color(toast_color) | bold,
                filler(),
                text(hist_badge) | dim,
                text("Wayland evdev/uinput ") | dim,
            }),
        });

        Element base = vbox({
            header | borderRounded,
            hbox({left_panel, right_panel}) | flex,
            footer | borderRounded,
        });

        // --- Modal Overlays ---
        if (st.modal == ModalKind::EditMapping) {
            const bool is_cap = st.capture.active();
            std::optional<size_t> edit_idx =
                st.editing_existing ? std::optional<size_t>(st.edit_mapping_index) : std::nullopt;
            auto val = validate_mapping_draft(st.form_from, st.form_to, sel_dev, edit_idx);

            auto make_val_line = [](const FieldValidation& fv) -> Element {
                if (fv.empty) {
                    return text("   " + fv.message) | dim;
                }
                if (fv.valid) {
                    return text("   ✓ " + fv.message) | color(Color::Green);
                }
                return text("   ✗ " + fv.message) | color(Color::Red);
            };

            Element mode_explain =
                (st.form_mode == 0)
                    ? text("   Hold: Output stays held while trigger is held (best for modifiers/keys).") |
                          dim
                    : text("   Tap:  Fires instant press + release (best for shortcuts like Alt+Left).") |
                          dim;

            auto modal_box =
                vbox({
                    text(st.editing_existing ? " Edit Mapping Rule " : " Add Mapping Rule ") |
                        bold | color(Color::Cyan) | center,
                    separator(),
                    hbox({text(" From: ") | size(WIDTH, EQUAL, 9), input_from->Render() | flex,
                          text(" "), btn_rec_from->Render()}),
                    make_val_line(val.from),
                    val.duplicate_trigger
                        ? (text("   ✗ " + val.duplicate_error) | color(Color::Red) | bold)
                        : text(""),
                    hbox({text(" To:   ") | size(WIDTH, EQUAL, 9), input_to->Render() | flex,
                          text(" "), btn_rec_to->Render()}),
                    make_val_line(val.to),
                    separator(),
                    hbox({text(" Mode: ") | size(WIDTH, EQUAL, 9), mode_toggle->Render()}),
                    mode_explain,
                    hbox({text(" Desc: ") | size(WIDTH, EQUAL, 9), input_desc->Render() | flex}),
                    is_cap ? (text(" ● " + st.capture_hint) | color(Color::Yellow) | bold)
                           : text(""),
                    st.form_error.empty()
                        ? text("")
                        : (text(" ✗ " + st.form_error) | color(Color::Red) | bold),
                    separator(),
                    hbox({btn_map_save->Render(), text(" "), btn_open_presets->Render(), filler(),
                          btn_map_cancel->Render()}),
                }) |
                borderStyled(ROUNDED, Color::Cyan) | clear_under |
                size(WIDTH, GREATER_THAN, fit_width(72)) | center;
            return dbox({base, modal_box});
        }

        if (st.modal == ModalKind::Presets) {
            auto modal_box =
                vbox({
                    text(" Common Remapping Presets ") | bold | color(Color::Cyan) | center,
                    separator(),
                    text(" Select a template to fill the mapping form (you can edit it afterward):") |
                        dim,
                    preset_menu->Render() | vscroll_indicator | frame | size(HEIGHT, EQUAL, 10),
                    separator(),
                    hbox({btn_preset_apply->Render(), filler(), btn_preset_back->Render()}),
                }) |
                borderStyled(ROUNDED, Color::Cyan) | clear_under |
                size(WIDTH, GREATER_THAN, fit_width(74)) | center;
            return dbox({base, modal_box});
        }

        if (st.modal == ModalKind::AddDevice) {
            auto val = validate_device_draft(st.dev_form_name, st.dev_form_vid, st.dev_form_pid);
            Element custom_val =
                val.valid ? (text(" ✓ Valid profile criteria") | color(Color::Green))
                          : (text(" ○ " + val.error) | dim);

            auto modal_box =
                vbox({
                    text(" Add Device Profile ") | bold | color(Color::Cyan) | center,
                    separator(),
                    text(" Option A: Pick detected hardware from daemon:") | bold,
                    (st.detected_labels.empty()
                         ? text("   (daemon offline or no devices detected)") | dim |
                               size(HEIGHT, EQUAL, 4)
                         : detected_menu->Render() | vscroll_indicator | frame |
                               size(HEIGHT, EQUAL, 6)),
                    hbox({btn_add_detected->Render()}),
                    separator(),
                    text(" Option B: Match manually (name substring and/or VID/PID):") | bold,
                    hbox({text(" Name:      ") | size(WIDTH, EQUAL, 13),
                          input_add_dev_name->Render() | flex}),
                    hbox({text(" Vendor ID: ") | size(WIDTH, EQUAL, 13),
                          input_add_dev_vid->Render() | flex}),
                    hbox({text(" Prod ID:   ") | size(WIDTH, EQUAL, 13),
                          input_add_dev_pid->Render() | flex}),
                    custom_val,
                    st.dev_form_error.empty()
                        ? text("")
                        : (text(" ✗ " + st.dev_form_error) | color(Color::Red) | bold),
                    separator(),
                    hbox({btn_add_custom->Render(), filler(), btn_add_dev_cancel->Render()}),
                }) |
                borderStyled(ROUNDED, Color::Cyan) | clear_under |
                size(WIDTH, GREATER_THAN, fit_width(70)) | center;
            return dbox({base, modal_box});
        }

        if (st.modal == ModalKind::EditDevice) {
            auto val = validate_device_draft(st.dev_form_name, st.dev_form_vid, st.dev_form_pid);
            Element val_el =
                val.valid ? (text(" ✓ Valid profile criteria") | color(Color::Green))
                          : (text(" ✗ " + val.error) | color(Color::Red));

            auto modal_box =
                vbox({
                    text(" Edit Device Profile ") | bold | color(Color::Cyan) | center,
                    separator(),
                    chk_dev_enabled->Render(),
                    separator(),
                    hbox({text(" Name:      ") | size(WIDTH, EQUAL, 13),
                          input_edit_dev_name->Render() | flex}),
                    hbox({text(" Vendor ID: ") | size(WIDTH, EQUAL, 13),
                          input_edit_dev_vid->Render() | flex}),
                    hbox({text(" Prod ID:   ") | size(WIDTH, EQUAL, 13),
                          input_edit_dev_pid->Render() | flex}),
                    val_el,
                    st.dev_form_error.empty()
                        ? text("")
                        : (text(" ✗ " + st.dev_form_error) | color(Color::Red) | bold),
                    separator(),
                    hbox({btn_edit_dev_save->Render(), filler(), btn_edit_dev_cancel->Render()}),
                }) |
                borderStyled(ROUNDED, Color::Cyan) | clear_under |
                size(WIDTH, GREATER_THAN, fit_width(64)) | center;
            return dbox({base, modal_box});
        }

        if (st.modal == ModalKind::Confirm) {
            Elements body;
            for (const auto& line : st.confirm_lines) {
                body.push_back(text(" " + line));
            }
            Color border_col =
                (st.confirm_ok_tone == BtnTone::Danger) ? Color::Red : Color::Yellow;
            auto modal_box =
                vbox({
                    text(st.confirm_title) | bold | color(border_col) | center,
                    separator(),
                    vbox(std::move(body)),
                    separator(),
                    hbox({btn_confirm_cancel->Render(), filler(), btn_confirm_ok->Render()}),
                }) |
                borderStyled(ROUNDED, border_col) | clear_under |
                size(WIDTH, GREATER_THAN, fit_width(60)) | center;
            return dbox({base, modal_box});
        }

        if (st.modal == ModalKind::SavePreview) {
            auto diff = st.model.compute_diff();
            Elements diff_rows;
            if (diff.empty()) {
                diff_rows.push_back(
                    text(" No pending edits vs saved file. Saving will re-write & reload daemon.") |
                    dim);
            } else {
                for (const auto& entry : diff.entries) {
                    switch (entry.kind) {
                        case DiffKind::Added:
                            diff_rows.push_back(text(" + " + entry.text) | color(Color::Green));
                            break;
                        case DiffKind::Modified:
                            diff_rows.push_back(text(" ~ " + entry.text) | color(Color::Yellow));
                            break;
                        case DiffKind::Removed:
                            diff_rows.push_back(text(" - " + entry.text) | color(Color::Red));
                            break;
                    }
                }
            }

            std::string summary =
                diff.empty()
                    ? "Summary: Up to date"
                    : std::format("Summary: +{} added   ~{} modified   -{} removed",
                                  diff.added, diff.modified, diff.removed);

            auto modal_box =
                vbox({
                    text(" Save & Apply Configuration ") | bold | color(Color::Cyan) | center,
                    separator(),
                    text(" Target: " + st.config_path),
                    text(st.daemon_connected
                             ? " Daemon: Connected (will hot-reload immediately after atomic save)"
                             : " Daemon: Offline (will write YAML atomically to disk only)") |
                        dim,
                    text(" " + summary) | bold,
                    st.daemon_reload_pending
                        ? (text(" ⚠ File already saved, but the daemon is running stale "
                                "config — Save & Apply will retry the reload") |
                           color(Color::Yellow) | bold)
                        : text(""),
                    separator(),
                    vbox(std::move(diff_rows)) | vscroll_indicator | yframe |
                        size(HEIGHT, LESS_THAN, 12),
                    st.save_modal_error.empty()
                        ? text("")
                        : (text(" ✗ " + st.save_modal_error) | color(Color::Red) | bold),
                    separator(),
                    hbox({btn_save_confirm->Render(), text(" "), btn_save_revert->Render(),
                          filler(), btn_save_cancel->Render()}),
                }) |
                borderStyled(ROUNDED, Color::Cyan) | clear_under |
                size(WIDTH, GREATER_THAN, fit_width(70)) | center;
            return dbox({base, modal_box});
        }

        if (st.modal == ModalKind::UnsavedQuit) {
            auto diff = st.model.compute_diff();
            const bool reload_only = st.daemon_reload_pending && !st.model.is_dirty();
            Element lead_line =
                reload_only
                    ? (text(" Config is saved on disk, but the daemon reload previously failed.") |
                       color(Color::Yellow) | bold)
                    : (text(std::format(" You have {} unsaved change{} (+{} ~{} -{}).",
                                        diff.total(), diff.total() == 1 ? "" : "s",
                                        diff.added, diff.modified, diff.removed)) |
                       bold);
            Element hint_line =
                reload_only
                    ? text(" Choose Save & Quit to retry daemon reload, or Discard & Quit to exit.")
                    : text(" Choose whether to save before exiting, or cancel to keep editing.");
            auto modal_box =
                vbox({
                    text(reload_only ? " Daemon Reload Pending " : " Unsaved Changes ") | bold |
                        color(Color::Yellow) | center,
                    separator(),
                    lead_line,
                    hint_line,
                    st.save_modal_error.empty()
                        ? text("")
                        : (text(" ✗ " + st.save_modal_error) | color(Color::Red) | bold),
                    separator(),
                    hbox({btn_quit_cancel->Render(), filler(), btn_quit_save->Render(), text(" "),
                          btn_quit_discard->Render()}),
                }) |
                borderStyled(ROUNDED, Color::Yellow) | clear_under |
                size(WIDTH, GREATER_THAN, fit_width(64)) | center;
            return dbox({base, modal_box});
        }

        if (st.modal == ModalKind::Settings) {
            auto parsed_to = validate_settings_draft(st.settings_timeout_str);
            Element to_val =
                parsed_to
                    ? (text(std::format(" ✓ {} ms (wait before grabbing held keys)", *parsed_to)) |
                       color(Color::Green))
                    : (text(" ✗ " + parsed_to.error()) | color(Color::Red));

            auto modal_box =
                vbox({
                    text(" Global Settings ") | bold | color(Color::Cyan) | center,
                    separator(),
                    hbox({text(" Grab Timeout (ms): ") | size(WIDTH, EQUAL, 21),
                          input_grab_timeout->Render() | flex}),
                    to_val,
                    separator(),
                    chk_wayland_only->Render(),
                    st.settings_error.empty()
                        ? text("")
                        : (text(" ✗ " + st.settings_error) | color(Color::Red) | bold),
                    separator(),
                    hbox({btn_settings_save->Render(), text(" "), btn_settings_revert->Render(),
                          filler(), btn_settings_cancel->Render()}),
                }) |
                borderStyled(ROUNDED, Color::Cyan) | clear_under |
                size(WIDTH, GREATER_THAN, fit_width(66)) | center;
            return dbox({base, modal_box});
        }

        if (st.modal == ModalKind::Monitor) {
            Elements lines;
            if (st.monitor_lines.empty()) {
                lines.push_back(text(" Waiting for input events on grabbed devices...") | dim);
            } else {
                for (const auto& l : st.monitor_lines) {
                    lines.push_back(text(" " + l));
                }
                if (!st.monitor_frozen) {
                    lines.back() |= focus;
                }
            }
            Element status_line =
                st.monitor_frozen
                    ? (text(" Display: PAUSED (new events suppressed)") | color(Color::Yellow) |
                       bold)
                    : (text(" Display: LIVE (streaming from daemon)") | color(Color::Green));

            auto modal_box =
                vbox({
                    text(" Live Event Monitor ") | bold | color(Color::Cyan) | center,
                    separator(),
                    status_line,
                    vbox(std::move(lines)) | vscroll_indicator | yframe | size(HEIGHT, EQUAL, 15),
                    separator(),
                    hbox({btn_mon_freeze->Render(), text(" "), btn_mon_clear->Render(), filler(),
                          btn_mon_close->Render()}),
                }) |
                borderStyled(ROUNDED, Color::Cyan) | clear_under |
                size(WIDTH, GREATER_THAN, fit_width(74)) | center;
            return dbox({base, modal_box});
        }

        if (st.modal == ModalKind::Help) {
            auto left_col = vbox({
                text(" Navigation") | bold | color(Color::Cyan),
                text("   Tab / ← / → / h / l   Switch Devices / Mappings pane"),
                text("   1 / 2 or Click        Focus Devices or Mappings pane"),
                text("   ↑ / ↓ / j / k         Move selection within active pane"),
                text("   Home / End / PgUp/Dn  Jump in active list"),
                text(""),
                text(" Safe Editing") | bold | color(Color::Cyan),
                text("   a                     Add Device or Mapping Rule"),
                text("   Enter / e             Edit selected Device or Rule"),
                text("   Del / x               Delete (opens Cancel-first confirm)"),
                text("   u / Ctrl+R            Undo / Redo (up to 50 steps)"),
                text("   s / Ctrl+S            Preview diff, Save & Reload daemon"),
            });
            auto right_col = vbox({
                text(" Daemon & Tools") | bold | color(Color::Cyan),
                text("   P (Shift+P)           Pause / Resume remapping (confirmed)"),
                text("   m                     Live Event Monitor"),
                text("   g                     Global Settings & Revert All"),
                text("   r                     Refresh daemon & hardware status"),
                text("   q / Ctrl+C            Quit (prompts if unsaved)"),
                text(""),
                text(" Key Names & Modes") | bold | color(Color::Cyan),
                text("   Mouse: BTN_SIDE, BTN_EXTRA, BTN_MIDDLE"),
                text("   Aliases: CTRL, SHIFT, ALT, SUPER, ESC, SPACE"),
                text("   Hold: stays pressed | Tap: instant press+release"),
                text("   In Editor: F2 = Record From, F3 = Record To"),
            });
            auto modal_box =
                vbox({
                    text(" Help & Key Reference ") | bold | color(Color::Cyan) | center,
                    separator(),
                    hbox({left_col | flex, text(" "), separator(), text(" "), right_col | flex}),
                    separator(),
                    hbox({filler(), btn_help_close->Render()}),
                }) |
                borderStyled(ROUNDED, Color::Cyan) | clear_under |
                size(WIDTH, GREATER_THAN, fit_width(76)) | center;
            return dbox({base, modal_box});
        }

        return base;
    });

    auto with_keys = CatchEvent(renderer, [&](Event ev) {
        // Live input capture swallows everything except Custom redraw and Esc cancel.
        if (st.capture.active()) {
            if (ev == Event::Custom) {
                return false;
            }
            if (ev == Event::Escape) {
                stop_capture();
                return true;
            }
            if (ev == Event::Special("\x03")) {
                stop_capture();
                return true;
            }
            return true;
        }

        // Modal event handling
        if (st.modal != ModalKind::None) {
            if (ev == Event::Special("\x03")) {
                stop_capture();
                stop_monitor();
                if (st.modal == ModalKind::UnsavedQuit) {
                    // Already asking about unsaved changes: another Ctrl-C
                    // must not silently discard them (L6). Esc cancels.
                    return true;
                }
                if (st.model.is_dirty() || st.daemon_reload_pending) {
                    open_unsaved_quit();
                } else {
                    request_exit();
                }
                return true;
            }
            if (ev == Event::Escape) {
                if (st.modal == ModalKind::Confirm && confirm_cancel_action) {
                    confirm_cancel_action();
                } else if (st.modal == ModalKind::Presets) {
                    set_modal(ModalKind::EditMapping);
                    input_from->TakeFocus();
                } else {
                    stop_capture();
                    stop_monitor();
                    set_modal(ModalKind::None);
                }
                return true;
            }
            if (st.modal == ModalKind::EditMapping) {
                if (ev == Event::F2) {
                    start_capture(false);
                    return true;
                }
                if (ev == Event::F3) {
                    start_capture(true);
                    return true;
                }
            }
            if (st.modal == ModalKind::Presets && ev == Event::Return) {
                if (preset_menu->Focused()) {
                    apply_selected_preset();
                    return true;
                }
            }
            return false;
        }

        // --- Main Screen (ModalKind::None) ---
        if (ev == Event::Special("\x03") || ev == Event::Character('q')) {
            if (st.model.is_dirty() || st.daemon_reload_pending) {
                open_unsaved_quit();
            } else {
                request_exit();
            }
            return true;
        }

        // Mouse hit-testing strictly switches focus & selects row; never triggers edits/deletes.
        if (ev.is_mouse()) {
            const auto& m = ev.mouse();
            if (m.button == Mouse::Left && m.motion == Mouse::Pressed) {
                if (st.devices_box.Contain(m.x, m.y)) {
                    switch_pane(ActivePane::Devices);
                    device_menu->OnEvent(ev);
                    commit_device_selection();
                    return true;
                }
                if (st.mappings_box.Contain(m.x, m.y)) {
                    switch_pane(ActivePane::Mappings);
                    mapping_menu->OnEvent(ev);
                    commit_mapping_selection();
                    return true;
                }
                return true;
            }
            if (m.button == Mouse::WheelUp || m.button == Mouse::WheelDown) {
                // Wheel focuses the pane it scrolls, matching click behavior.
                if (st.devices_box.Contain(m.x, m.y)) {
                    switch_pane(ActivePane::Devices);
                    device_menu->OnEvent(ev);
                    commit_device_selection();
                    return true;
                }
                if (st.mappings_box.Contain(m.x, m.y)) {
                    switch_pane(ActivePane::Mappings);
                    mapping_menu->OnEvent(ev);
                    commit_mapping_selection();
                    return true;
                }
                return true;
            }
            return true;
        }

        // Pane switching (works even when lists are empty)
        if (ev == Event::Tab || ev == Event::TabReverse) {
            switch_pane(st.active_pane == ActivePane::Devices ? ActivePane::Mappings
                                                              : ActivePane::Devices);
            return true;
        }
        if (ev == Event::ArrowLeft || ev == Event::Character('h') || ev == Event::Character('1')) {
            switch_pane(ActivePane::Devices);
            return true;
        }
        if (ev == Event::ArrowRight || ev == Event::Character('l') || ev == Event::Character('2')) {
            switch_pane(ActivePane::Mappings);
            return true;
        }

        // Vertical navigation strictly isolated inside the active pane
        auto forward_to_active_menu = [&](Event nav_ev) {
            if (st.active_pane == ActivePane::Devices) {
                device_menu->OnEvent(nav_ev);
                commit_device_selection();
            } else {
                mapping_menu->OnEvent(nav_ev);
                commit_mapping_selection();
            }
        };

        if (ev == Event::ArrowUp || ev == Event::ArrowDown || ev == Event::Home ||
            ev == Event::End || ev == Event::PageUp || ev == Event::PageDown) {
            forward_to_active_menu(ev);
            return true;
        }
        if (ev == Event::Character('k')) {
            forward_to_active_menu(Event::ArrowUp);
            return true;
        }
        if (ev == Event::Character('j')) {
            forward_to_active_menu(Event::ArrowDown);
            return true;
        }

        // Context-aware primary actions
        if (ev == Event::Character('a')) {
            if (st.active_pane == ActivePane::Devices) {
                open_add_device();
            } else {
                open_add_mapping();
            }
            return true;
        }
        if (ev == Event::Return || ev == Event::Character('e')) {
            if (st.active_pane == ActivePane::Devices) {
                open_edit_device();
            } else {
                open_edit_mapping();
            }
            return true;
        }
        if (ev == Event::Delete || ev == Event::Character('x')) {
            if (st.active_pane == ActivePane::Devices) {
                open_confirm(ConfirmAction::DeleteDevice);
            } else {
                open_confirm(ConfirmAction::DeleteMapping);
            }
            return true;
        }
        if (ev == Event::Character('d')) {
            set_status(st, StatusTone::Info,
                       "Safe mode: press 'x' or Del to delete (with confirmation)");
            return true;
        }

        // Undo / Redo
        if (ev == Event::Character('u')) {
            if (auto msg = st.model.undo(); msg) {
                sync_labels();
                set_status(st, StatusTone::Info, *msg);
            } else {
                set_status(st, StatusTone::Info, "Nothing to undo");
            }
            return true;
        }
        if (ev == Event::Special("\x12")) {  // Ctrl+R
            if (auto msg = st.model.redo(); msg) {
                sync_labels();
                set_status(st, StatusTone::Info, *msg);
            } else {
                set_status(st, StatusTone::Info, "Nothing to redo");
            }
            return true;
        }

        // Save, Pause, Monitor, Settings, Refresh, Help
        if (ev == Event::Character('s') || ev == Event::Special("\x13")) {  // s or Ctrl+S
            open_save_preview();
            return true;
        }
        if (ev == Event::Character('P')) {
            open_confirm(ConfirmAction::TogglePause);
            return true;
        }
        if (ev == Event::Character('m')) {
            open_monitor();
            return true;
        }
        if (ev == Event::Character('g')) {
            open_settings();
            return true;
        }
        if (ev == Event::Character('r')) {
            refresh_daemon_state(st, client);
            std::string note = "Refreshed daemon & hardware status";
            StatusTone tone = StatusTone::Info;
            if (!st.model.is_dirty()) {
                // Clean model: pick up external edits (M28) instead of
                // silently keeping the stale in-memory copy until save.
                if (auto loaded = load_config(st.config_path); loaded) {
                    if (*loaded != st.model.config()) {
                        st.model = TuiModel(std::move(*loaded));
                        note = "Refreshed, and reloaded config from disk";
                    }
                    refresh_disk_stamp(st);
                } else {
                    std::error_code rec;
                    if (std::filesystem::exists(st.config_path, rec)) {
                        tone = StatusTone::Warning;
                        note = std::format("Refreshed daemon, but config on disk is invalid: {}",
                                           loaded.error());
                    }
                }
            } else if (disk_changed_externally(st)) {
                tone = StatusTone::Warning;
                note = "Refreshed daemon status (config changed on disk; "
                       "resolve unsaved changes before saving over it)";
            }
            sync_labels();
            set_status(st, tone, note);
            return true;
        }
        if (ev == Event::Character('?') || ev == Event::F1) {
            set_modal(ModalKind::Help);
            btn_help_close->TakeFocus();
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

}  // namespace input_remapper
