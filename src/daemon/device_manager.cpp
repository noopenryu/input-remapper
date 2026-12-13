#include "daemon/device_manager.hpp"

#include "common/key_codes.hpp"
#include "common/logger.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <limits>
#include <linux/input.h>
#include <set>

namespace input_remapper {
namespace {

std::string to_lower(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char ch : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

bool contains_case_insensitive(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) {
        return true;
    }
    auto h = to_lower(haystack);
    auto n = to_lower(needle);
    return h.find(n) != std::string::npos;
}

std::string describe_batch_virtual(const OutputBatch& batch) {
    std::string out;
    for (const auto& item : batch.span()) {
        if (item.target != OutputTarget::VirtualEmitter || item.ev.type != EV_KEY) {
            continue;
        }
        if (!out.empty()) {
            out += ", ";
        }
        out += std::format("{}:{}", key_name_from_code(item.ev.code), item.ev.value);
    }
    return out;
}

std::string format_profile_label(const DeviceProfile& profile) {
    if (!profile.name.empty()) {
        return profile.name;
    }
    auto fmt_opt = [](std::optional<uint16_t> v) -> std::string {
        return v ? std::format("0x{:04x}", *v) : std::string("any");
    };
    return std::format("{}:{}", fmt_opt(profile.vendor_id), fmt_opt(profile.product_id));
}

std::vector<std::string> collect_event_paths() {
    std::error_code ec;
    std::vector<std::string> paths;
    for (const auto& entry : std::filesystem::directory_iterator("/dev/input", ec)) {
        auto filename = entry.path().filename().string();
        if (filename.starts_with("event")) {
            paths.push_back(entry.path().string());
        }
    }
    std::ranges::sort(paths);
    return paths;
}

}  // namespace

std::expected<void, std::string> DeviceManager::init() {
    auto kbd = UinputDevice::create_virtual_keyboard();
    if (!kbd) {
        return std::unexpected(kbd.error());
    }
    virtual_keyboard_ = std::move(*kbd);

    auto mouse = UinputDevice::create_virtual_mouse();
    if (!mouse) {
        return std::unexpected(mouse.error());
    }
    virtual_mouse_ = std::move(*mouse);

    // Register the shared virtual keyboard's event fd for LED mirroring
    // when an epoll callback is already installed (M21).
    if (fd_change_cb_ && virtual_keyboard_event_fd_ < 0) {
        if (virtual_keyboard_.enable_event_reading()) {
            const int fd = virtual_keyboard_.event_fd();
            if (fd >= 0 && fd_change_cb_(fd, true)) {
                virtual_keyboard_event_fd_ = fd;
            }
        }
    }
    return {};
}

void DeviceManager::set_fd_change_callback(FdChangeCallback cb) {
    fd_change_cb_ = std::move(cb);
    // Late registration (called again from the run loop): hook up the
    // virtual keyboard fd if init() ran before any callback existed.
    if (fd_change_cb_ && virtual_keyboard_.valid() && virtual_keyboard_event_fd_ < 0) {
        if (virtual_keyboard_.enable_event_reading()) {
            const int fd = virtual_keyboard_.event_fd();
            if (fd >= 0 && fd_change_cb_(fd, true)) {
                virtual_keyboard_event_fd_ = fd;
            }
        }
    }
}

int DeviceManager::retry_delay_ms(int attempts) noexcept {
    if (attempts <= 0) return 1000;
    int shift = std::min(attempts, 5);
    return std::min(30000, 1000 << shift);
}

void DeviceManager::schedule_retry(const std::string& path) {
    auto it = pending_retries_.find(path);
    int attempts = (it == pending_retries_.end()) ? 0 : it->second.attempts;
    if (attempts >= kMaxRetryAttempts) {
        pending_retries_.erase(path);
        log_debug("Giving up timed retries for '{}' after {} attempts", path, attempts);
        return;
    }
    pending_retries_[path] = PendingRetry{
        .next_attempt = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(retry_delay_ms(attempts)),
        .attempts = attempts + 1,
    };
}

void DeviceManager::schedule_retry(const std::string& path,
                                   std::chrono::steady_clock::duration delay) {
    auto it = pending_retries_.find(path);
    int attempts = (it == pending_retries_.end()) ? 0 : it->second.attempts;
    if (attempts >= kMaxRetryAttempts) {
        pending_retries_.erase(path);
        log_debug("Giving up timed retries for '{}' after {} attempts", path, attempts);
        return;
    }
    pending_retries_[path] = PendingRetry{
        .next_attempt = std::chrono::steady_clock::now() + delay,
        .attempts = attempts + 1,
    };
}

int DeviceManager::next_retry_timeout_ms() const noexcept {
    if (pending_retries_.empty()) {
        return -1;
    }
    auto earliest = std::chrono::steady_clock::time_point::max();
    for (const auto& [path, retry] : pending_retries_) {
        (void)path;
        if (retry.next_attempt < earliest) {
            earliest = retry.next_attempt;
        }
    }
    const auto now = std::chrono::steady_clock::now();
    if (earliest <= now) {
        return 0;
    }
    const auto rem_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(earliest - now).count();
    return static_cast<int>(
        std::min<int64_t>(rem_ms, std::numeric_limits<int>::max()));
}

size_t DeviceManager::retry_due_devices(const FdChangeCallback& on_fd_change) {
    const auto now = std::chrono::steady_clock::now();
    std::vector<std::string> due;
    for (const auto& [path, retry] : pending_retries_) {
        if (retry.next_attempt <= now) {
            due.push_back(path);
        }
    }
    size_t attempted = 0;
    for (const auto& path : due) {
        ++attempted;
        log_debug("Retrying device '{}' (timed reopen, M22)", path);
        if (auto it = devices_.find(path); it != devices_.end()) {
            // Known device whose grab/passthrough failed: retry in place.
            if (configure_device(it->second, current_config_) != ConfigureResult::Failed) {
                pending_retries_.erase(path);
            }
        } else {
            // try_add_device re-schedules on open failure and clears the
            // pending entry when configuration succeeds or is not needed.
            try_add_device(path, current_config_, on_fd_change);
        }
    }
    return attempted;
}

void DeviceManager::register_passthrough_fd(ManagedDevice& dev) {
    if (!dev.passthrough.has_value() || !fd_change_cb_) {
        return;
    }
    if (!dev.passthrough->enable_event_reading()) {
        log_debug("Could not enable LED reads on passthrough for '{}'", dev.evdev.name());
        return;
    }
    int fd = dev.passthrough->event_fd();
    if (fd < 0) return;
    if (!fd_change_cb_(fd, true)) {
        log_warn("Could not register passthrough event fd for '{}'; LED mirroring off",
                 dev.evdev.name());
        return;
    }
    passthrough_fd_to_path_[fd] = dev.evdev.path();
}

void DeviceManager::unregister_passthrough_fd(ManagedDevice& dev) {
    if (!dev.passthrough.has_value()) return;
    int fd = dev.passthrough->event_fd();
    if (fd < 0) return;
    if (fd_change_cb_) {
        fd_change_cb_(fd, false);
    }
    passthrough_fd_to_path_.erase(fd);
}

bool DeviceManager::process_uinput_fd(int fd) {
    const bool is_virtual_kbd = (fd == virtual_keyboard_event_fd_ && virtual_keyboard_.valid());
    auto pt_it = passthrough_fd_to_path_.find(fd);
    if (!is_virtual_kbd && pt_it == passthrough_fd_to_path_.end()) {
        return false;
    }

    if (is_virtual_kbd) {
        InputEvent ev{};
        while (virtual_keyboard_.read_kernel_event(ev)) {
            if (ev.type != EV_LED) continue;
            // Shared virtual keyboard: broadcast LED state to every grabbed
            // physical device that exposes this LED code (M21).
            for (auto& [path, dev] : devices_) {
                (void)path;
                if (dev.evdev.is_grabbed() && dev.evdev.has_event_code(EV_LED, ev.code)) {
                    dev.evdev.write_event(ev.type, ev.code, ev.value);
                }
            }
        }
        return true;
    }

    auto dev_it = devices_.find(pt_it->second);
    if (dev_it == devices_.end()) {
        passthrough_fd_to_path_.erase(pt_it);
        return true;
    }
    ManagedDevice& dev = dev_it->second;
    if (!dev.passthrough.has_value()) return true;
    InputEvent ev{};
    while (dev.passthrough->read_kernel_event(ev)) {
        // Mirror compositor-originated LED/SW/SND state to the one physical
        // device this passthrough represents (M21). EV_FF is deliberately
        // not forwarded (per-device effect IDs; see class comment).
        if (ev.type == EV_LED || ev.type == EV_SW || ev.type == EV_SND) {
            if (dev.evdev.has_event_code(ev.type, ev.code)) {
                dev.evdev.write_event(ev.type, ev.code, ev.value);
            }
        }
    }
    return true;
}

const DeviceProfile* DeviceManager::match_profile(const EvdevDevice& dev, const AppConfig& cfg) {
    const std::string dev_name = dev.name();
    for (const auto& profile : cfg.devices) {
        if (profile.vendor_id.has_value() && *profile.vendor_id != dev.vendor_id()) {
            continue;
        }
        if (profile.product_id.has_value() && *profile.product_id != dev.product_id()) {
            continue;
        }
        if (!profile.name.empty() && !contains_case_insensitive(dev_name, profile.name)) {
            continue;
        }
        return &profile;
    }
    return nullptr;
}

DeviceManager::ConfigureResult DeviceManager::configure_device(ManagedDevice& dev,
                                                                   const AppConfig& cfg) {
    OutputBatch flush_batch;
    dev.engine->flush_active(flush_batch);
    emit_batch(dev, flush_batch);

    const DeviceProfile* profile = match_profile(dev.evdev, cfg);
    if (profile == nullptr || !profile->enabled || profile->mappings.empty()) {
        dev.evdev.ungrab();
        unregister_passthrough_fd(dev);
        dev.passthrough.reset();
        dev.engine->load_rules({});
        dev.matched_profile = (profile != nullptr) ? format_profile_label(*profile) : std::string{};
        return ConfigureResult::NotNeeded;
    }

    const bool was_grabbed = dev.evdev.is_grabbed();
    dev.matched_profile = format_profile_label(*profile);
    dev.engine->load_rules(profile->mappings);
    dev.engine->set_paused(paused_);

    if (!dev.passthrough.has_value()) {
        auto pt = UinputDevice::create_passthrough(dev.evdev);
        if (!pt) {
            log_error("Cannot create passthrough for '{}': {}", dev.evdev.name(), pt.error());
            schedule_retry(dev.evdev.path());
            return ConfigureResult::Failed;
        }
        dev.passthrough = std::move(*pt);
        register_passthrough_fd(dev);  // LED/SW/SND mirroring (M21)
    }

    if (!dev.evdev.is_grabbed()) {
        if (auto grabbed = dev.evdev.grab_safe(cfg.grab_timeout_ms); !grabbed) {
            log_error("{}", grabbed.error());
            unregister_passthrough_fd(dev);
            dev.passthrough.reset();
            schedule_retry(dev.evdev.path());  // timed retry, not just next reload (M22)
            return ConfigureResult::Failed;
        }
    }

    // M16/L12/C6: reconcile physically held keys safely (single Hold activation,
    // no Tap re-fire, no chord double-trigger, EV_SYN for passthrough presses).
    std::set<uint16_t> held_set;
    for (uint16_t code : dev.engine->pressed_codes()) held_set.insert(code);
    for (uint16_t code : dev.evdev.pressed_key_codes()) held_set.insert(code);
    std::vector<uint16_t> held(held_set.begin(), held_set.end());
    OutputBatch batch;
    dev.engine->reconcile_held(held, batch, /*emit_passthrough=*/!was_grabbed);
    emit_batch(dev, batch);
    return ConfigureResult::Grabbed;
}

void DeviceManager::try_add_device(const std::string& path,
                                   const AppConfig& cfg,
                                   const FdChangeCallback& on_fd_change) {
    if (devices_.contains(path)) {
        return;
    }

    auto opened = EvdevDevice::open(path);
    if (!opened) {
        // Transient open failures (device not ready yet, permissions still
        // settling) are retried on the timed schedule instead of waiting
        // for a replug (M22). Ineligible devices below are not scheduled:
        // they are present and classified out, now and on every retry.
        log_debug("Skipping '{}': {}", path, opened.error());
        schedule_retry(path);
        return;
    }

    if (opened->is_virtual_self()) {
        log_debug("Ignoring own virtual device '{}' ({})", opened->name(), path);
        pending_retries_.erase(path);
        return;
    }

    // Classification normally requires keyboard/mouse capabilities, but an
    // explicitly matching profile must be honored even for devices that
    // expose neither has_* set (macro pads, BTN_EXTRA-only devices, ...) (M23).
    if (!opened->has_keyboard_keys() && !opened->has_mouse_buttons() &&
        match_profile(*opened, cfg) == nullptr) {
        log_debug("Ignoring non-key/mouse device '{}' ({})", opened->name(), path);
        pending_retries_.erase(path);
        return;
    }

    const int fd = opened->fd();
    ManagedDevice managed;
    managed.evdev = std::move(*opened);
    managed.engine = std::make_unique<RemapEngine>();

    const ConfigureResult cfg_res = configure_device(managed, cfg);

    log_info("Registered device '{}' ({}) [{:04x}:{:04x}] grabbed={}",
             managed.evdev.name(), path, managed.evdev.vendor_id(), managed.evdev.product_id(),
             managed.evdev.is_grabbed());

    // Clear pending retry unless configure_device() failed (it scheduled retry).
    if (cfg_res != ConfigureResult::Failed) {
        pending_retries_.erase(path);
    }
    fd_to_path_[fd] = path;
    devices_.emplace(path, std::move(managed));
    if (on_fd_change && !on_fd_change(fd, true)) {
        // M15: a grabbed device that epoll cannot watch would silently
        // swallow all input. Tear it down instead; hotplug/reload retries.
        log_error("epoll registration failed for device at {}; removing it", path);
        remove_device(path, {}, true);
    }
}

void DeviceManager::remove_device(const std::string& path,
                                  const FdChangeCallback& on_fd_change,
                                  bool schedule_reopen) {
    auto it = devices_.find(path);
    if (it == devices_.end()) {
        if (!schedule_reopen) {
            pending_retries_.erase(path);
        }
        return;
    }
    const int fd = it->second.evdev.fd();
    OutputBatch flush_batch;
    it->second.engine->flush_active(flush_batch);
    emit_batch(it->second, flush_batch);
    it->second.evdev.ungrab();
    unregister_passthrough_fd(it->second);

    log_info("Removed device '{}' ({})", it->second.evdev.name(), path);

    if (on_fd_change) {
        on_fd_change(fd, false);
    }
    fd_to_path_.erase(fd);
    devices_.erase(it);
    if (schedule_reopen) {
        // Timed reopen (M22): on unexpected disconnect/read error, retry in case
        // the same node reappears before/without a udev "add" event.
        schedule_retry(path);
    } else {
        pending_retries_.erase(path);
    }
}

void DeviceManager::scan_initial(const AppConfig& cfg, const FdChangeCallback& on_fd_change) {
    current_config_ = cfg;
    for (const auto& path : collect_event_paths()) {
        try_add_device(path, cfg, on_fd_change);
    }
}

void DeviceManager::handle_udev_event(const std::string& action,
                                      const std::string& devnode,
                                      const AppConfig& cfg,
                                      const FdChangeCallback& on_fd_change) {
    if (!devnode.starts_with("/dev/input/event")) {
        return;
    }
    current_config_ = cfg;
    if (action == "add") {
        try_add_device(devnode, cfg, on_fd_change);
    } else if (action == "change") {
        // M22: retry devices whose open/grab failed transiently, and devices
        // currently registered but ungrabbed. A plain re-add is a no-op in
        // try_add_device when the path is already known, so configure here.
        if (auto it = devices_.find(devnode); it != devices_.end()) {
            if (configure_device(it->second, cfg) != ConfigureResult::Failed) {
                pending_retries_.erase(devnode);
            }
        } else {
            try_add_device(devnode, cfg, on_fd_change);
        }
    } else if (action == "remove") {
        remove_device(devnode, on_fd_change, false);
    }
}

void DeviceManager::apply_config(const AppConfig& cfg) {
    current_config_ = cfg;
    for (auto& [path, dev] : devices_) {
        if (configure_device(dev, cfg) != ConfigureResult::Failed) {
            pending_retries_.erase(path);
        }
    }
    if (fd_change_cb_) {
        for (const auto& path : collect_event_paths()) {
            if (!devices_.contains(path)) {
                try_add_device(path, cfg, fd_change_cb_);
            }
        }
    }
}

void DeviceManager::set_paused(bool paused) {
    paused_ = paused;
    for (auto& [path, dev] : devices_) {
        OutputBatch flush_batch;
        dev.engine->set_paused(paused, &flush_batch);
        emit_batch(dev, flush_batch);
    }
}

void DeviceManager::ungrab_all() {
    for (auto& [path, dev] : devices_) {
        OutputBatch flush_batch;
        dev.engine->flush_active(flush_batch);
        emit_batch(dev, flush_batch);
        dev.evdev.ungrab();
        unregister_passthrough_fd(dev);
        dev.passthrough.reset();
    }
    if (virtual_keyboard_event_fd_ >= 0 && fd_change_cb_) {
        fd_change_cb_(virtual_keyboard_event_fd_, false);
        virtual_keyboard_event_fd_ = -1;
    }
    pending_retries_.clear();
    reset_virtual_refcounts();
}

bool DeviceManager::filter_virtual_key(uint16_t code, int32_t value, bool mouse_target) noexcept {
    if (code > KEY_MAX) {
        return false;
    }
    auto& refs = mouse_target ? virtual_mouse_refcount_ : virtual_keyboard_refcount_;
    if (value == 1) {
        return refs[code]++ == 0;
    }
    if (value == 0) {
        if (refs[code] == 0) return false;
        return --refs[code] == 0;
    }
    // Repeat (2) and any other value: forward only while held by someone.
    return refs[code] > 0;
}

void DeviceManager::emit_batch(ManagedDevice& dev, const OutputBatch& batch) {
    bool kbd_dirty = false;
    bool mouse_dirty = false;
    int write_failures = 0;

    for (const auto& item : batch.span()) {
        if (item.target == OutputTarget::Passthrough) {
            if (dev.passthrough.has_value()) {
                if (!dev.passthrough->emit(item.ev.type, item.ev.code, item.ev.value)) {
                    ++write_failures;
                }
            }
            continue;
        }

        if (item.ev.type == EV_SYN) {
            if (kbd_dirty) {
                if (!virtual_keyboard_.sync()) ++write_failures;
                kbd_dirty = false;
            }
            if (mouse_dirty) {
                if (!virtual_mouse_.sync()) ++write_failures;
                mouse_dirty = false;
            }
            continue;
        }

        const bool mouse_target =
            item.ev.type == EV_KEY &&
            (is_mouse_button(item.ev.code) || (item.ev.code >= BTN_MISC && item.ev.code <= BTN_TASK));
        if (mouse_target) {
            if (item.ev.type == EV_KEY && !filter_virtual_key(item.ev.code, item.ev.value, true)) {
                continue;
            }
            if (!virtual_mouse_.emit(item.ev.type, item.ev.code, item.ev.value)) ++write_failures;
            mouse_dirty = true;
        } else {
            if (item.ev.type == EV_KEY && !filter_virtual_key(item.ev.code, item.ev.value, false)) {
                continue;
            }
            if (!virtual_keyboard_.emit(item.ev.type, item.ev.code, item.ev.value)) ++write_failures;
            kbd_dirty = true;
        }
    }

    if (kbd_dirty && !virtual_keyboard_.sync()) ++write_failures;
    if (mouse_dirty && !virtual_mouse_.sync()) ++write_failures;
    if (write_failures > 0) {
        log_warn("uinput write failures in batch for '{}': {}", dev.evdev.name(), write_failures);
    }
}

bool DeviceManager::process_fd(int fd,
                               const CaptureCallback& on_capture,
                               const MonitorCallback& on_monitor,
                               const FdChangeCallback& on_fd_change) {
    auto path_it = fd_to_path_.find(fd);
    if (path_it == fd_to_path_.end()) {
        // Not a physical evdev fd: maybe a uinput event fd (LED mirroring, M21).
        return process_uinput_fd(fd);
    }
    const std::string path = path_it->second;
    auto dev_it = devices_.find(path);
    if (dev_it == devices_.end()) {
        return false;
    }

    ManagedDevice& dev = dev_it->second;
    // Name copy only when a capture/monitor consumer actually needs it (L11).
    const std::string dev_name =
        (on_capture || on_monitor) ? dev.evdev.name() : std::string{};
    OutputBatch batch;

    bool alive = dev.evdev.read_events([&](const InputEvent& ev) {
        if (on_capture && ev.type == EV_KEY && (ev.value == 0 || ev.value == 1)) {
            on_capture(ipc::CaptureEvent{dev_name, key_name_from_code(ev.code), ev.value});
        }

        if (!dev.evdev.is_grabbed()) {
            return;
        }
        ++events_processed_;

        batch.clear();
        dev.engine->process(ev, batch);
        emit_batch(dev, batch);

        if (on_monitor && ev.type == EV_KEY) {
            std::string out_desc = describe_batch_virtual(batch);
            if (out_desc.empty()) {
                // No virtual output: either a true passthrough or a swallowed
                // tap repeat/release. Say so instead of mislabeling (L3).
                out_desc = std::format("no virtual output (passthrough/swallowed) {}:{}",
                                       key_name_from_code(ev.code), ev.value);
            }
            on_monitor(ipc::MonitorEvent{
                dev_name,
                std::format("{}:{}", key_name_from_code(ev.code), ev.value),
                std::move(out_desc),
            });
        }
    });

    if (!alive) {
        remove_device(path, on_fd_change);
        return false;
    }
    return true;
}

std::vector<ipc::DeviceInfo> DeviceManager::list_devices() const {
    std::vector<ipc::DeviceInfo> out;
    out.reserve(devices_.size());
    for (const auto& [path, dev] : devices_) {
        ipc::DeviceInfo info;
        info.path = path;
        info.name = dev.evdev.name();
        info.vendor_id = dev.evdev.vendor_id();
        info.product_id = dev.evdev.product_id();
        info.is_keyboard = dev.evdev.has_keyboard_keys();
        info.is_mouse = dev.evdev.has_mouse_buttons();
        info.grabbed = dev.evdev.is_grabbed();
        info.matched_profile = dev.matched_profile;
        out.push_back(std::move(info));
    }
    std::ranges::sort(out, [](const ipc::DeviceInfo& a, const ipc::DeviceInfo& b) {
        return a.path < b.path;
    });
    return out;
}

size_t DeviceManager::active_grabbed_count() const noexcept {
    size_t count = 0;
    for (const auto& [path, dev] : devices_) {
        if (dev.evdev.is_grabbed()) {
            ++count;
        }
    }
    return count;
}

}  // namespace input_remapper
