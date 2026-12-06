#include "daemon/device_manager.hpp"

#include "common/key_codes.hpp"
#include "common/logger.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <linux/input.h>

namespace umr {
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
    return {};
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

void DeviceManager::configure_device(ManagedDevice& dev, const AppConfig& cfg) {
    OutputBatch flush_batch;
    dev.engine->flush_active(flush_batch);
    emit_batch(dev, flush_batch);

    const DeviceProfile* profile = match_profile(dev.evdev, cfg);
    if (profile == nullptr || !profile->enabled || profile->mappings.empty()) {
        dev.evdev.ungrab();
        dev.passthrough.reset();
        dev.engine->load_rules({});
        dev.matched_profile = (profile != nullptr) ? profile->name : std::string{};
        return;
    }

    dev.matched_profile = profile->name;
    dev.engine->load_rules(profile->mappings);
    dev.engine->set_paused(paused_);

    if (!dev.passthrough.has_value()) {
        auto pt = UinputDevice::create_passthrough(dev.evdev);
        if (!pt) {
            log_error("Cannot create passthrough for '{}': {}", dev.evdev.name(), pt.error());
            return;
        }
        dev.passthrough = std::move(*pt);
    }

    if (!dev.evdev.is_grabbed()) {
        if (auto grabbed = dev.evdev.grab_safe(cfg.grab_timeout_ms); !grabbed) {
            log_error("{}", grabbed.error());
            dev.passthrough.reset();
        }
    }
}

void DeviceManager::try_add_device(const std::string& path,
                                   const AppConfig& cfg,
                                   const FdChangeCallback& on_fd_change) {
    if (devices_.contains(path)) {
        return;
    }

    auto opened = EvdevDevice::open(path);
    if (!opened) {
        log_debug("Skipping '{}': {}", path, opened.error());
        return;
    }

    if (opened->is_virtual_self()) {
        log_debug("Ignoring own virtual device '{}' ({})", opened->name(), path);
        return;
    }

    if (!opened->has_keyboard_keys() && !opened->has_mouse_buttons()) {
        log_debug("Ignoring non-key/mouse device '{}' ({})", opened->name(), path);
        return;
    }

    const int fd = opened->fd();
    ManagedDevice managed;
    managed.evdev = std::move(*opened);
    managed.engine = std::make_unique<RemapEngine>();

    configure_device(managed, cfg);

    log_info("Registered device '{}' ({}) [{:04x}:{:04x}] grabbed={}",
             managed.evdev.name(), path, managed.evdev.vendor_id(), managed.evdev.product_id(),
             managed.evdev.is_grabbed());

    fd_to_path_[fd] = path;
    devices_.emplace(path, std::move(managed));
    if (on_fd_change) {
        on_fd_change(fd, true);
    }
}

void DeviceManager::remove_device(const std::string& path, const FdChangeCallback& on_fd_change) {
    auto it = devices_.find(path);
    if (it == devices_.end()) {
        return;
    }
    const int fd = it->second.evdev.fd();
    OutputBatch flush_batch;
    it->second.engine->flush_active(flush_batch);
    emit_batch(it->second, flush_batch);
    it->second.evdev.ungrab();

    log_info("Removed device '{}' ({})", it->second.evdev.name(), path);

    if (on_fd_change) {
        on_fd_change(fd, false);
    }
    fd_to_path_.erase(fd);
    devices_.erase(it);
}

void DeviceManager::scan_initial(const AppConfig& cfg, const FdChangeCallback& on_fd_change) {
    std::error_code ec;
    std::vector<std::string> paths;
    for (const auto& entry : std::filesystem::directory_iterator("/dev/input", ec)) {
        auto filename = entry.path().filename().string();
        if (filename.starts_with("event")) {
            paths.push_back(entry.path().string());
        }
    }
    std::ranges::sort(paths);
    for (const auto& path : paths) {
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
    if (action == "add") {
        try_add_device(devnode, cfg, on_fd_change);
    } else if (action == "remove") {
        remove_device(devnode, on_fd_change);
    }
}

void DeviceManager::apply_config(const AppConfig& cfg) {
    for (auto& [path, dev] : devices_) {
        configure_device(dev, cfg);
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
        dev.passthrough.reset();
    }
}

void DeviceManager::emit_batch(ManagedDevice& dev, const OutputBatch& batch) {
    bool kbd_dirty = false;
    bool mouse_dirty = false;

    for (const auto& item : batch.span()) {
        if (item.target == OutputTarget::Passthrough) {
            if (dev.passthrough.has_value()) {
                dev.passthrough->emit(item.ev.type, item.ev.code, item.ev.value);
            }
            continue;
        }

        if (item.ev.type == EV_SYN) {
            if (kbd_dirty) {
                virtual_keyboard_.sync();
                kbd_dirty = false;
            }
            if (mouse_dirty) {
                virtual_mouse_.sync();
                mouse_dirty = false;
            }
            continue;
        }

        if (item.ev.type == EV_KEY && is_mouse_button(item.ev.code)) {
            virtual_mouse_.emit(item.ev.type, item.ev.code, item.ev.value);
            mouse_dirty = true;
        } else {
            virtual_keyboard_.emit(item.ev.type, item.ev.code, item.ev.value);
            kbd_dirty = true;
        }
    }

    if (kbd_dirty) {
        virtual_keyboard_.sync();
    }
    if (mouse_dirty) {
        virtual_mouse_.sync();
    }
}

bool DeviceManager::process_fd(int fd,
                               const CaptureCallback& on_capture,
                               const MonitorCallback& on_monitor,
                               const FdChangeCallback& on_fd_change) {
    auto path_it = fd_to_path_.find(fd);
    if (path_it == fd_to_path_.end()) {
        return false;
    }
    const std::string path = path_it->second;
    auto dev_it = devices_.find(path);
    if (dev_it == devices_.end()) {
        return false;
    }

    ManagedDevice& dev = dev_it->second;
    const std::string dev_name = dev.evdev.name();
    OutputBatch batch;

    bool alive = dev.evdev.read_events([&](const InputEvent& ev) {
        ++events_processed_;

        if (on_capture && ev.type == EV_KEY && (ev.value == 0 || ev.value == 1)) {
            on_capture(ipc::CaptureEvent{dev_name, key_name_from_code(ev.code), ev.value});
        }

        if (!dev.evdev.is_grabbed()) {
            return;
        }

        batch.clear();
        dev.engine->process(ev, batch);
        emit_batch(dev, batch);

        if (on_monitor && ev.type == EV_KEY) {
            std::string out_desc = describe_batch_virtual(batch);
            if (out_desc.empty()) {
                out_desc = std::format("passthrough {}:{}", key_name_from_code(ev.code), ev.value);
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

}  // namespace umr
