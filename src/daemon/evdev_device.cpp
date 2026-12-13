#include "daemon/evdev_device.hpp"

#include "common/logger.hpp"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <linux/input.h>
#include <poll.h>
#include <unistd.h>
#include <utility>

namespace input_remapper {

EvdevDevice::~EvdevDevice() {
    close_resources();
}

EvdevDevice::EvdevDevice(EvdevDevice&& other) noexcept
    : fd_(std::exchange(other.fd_, -1)),
      dev_(std::exchange(other.dev_, nullptr)),
      path_(std::move(other.path_)),
      grabbed_(std::exchange(other.grabbed_, false)),
      writable_(std::exchange(other.writable_, false)) {}

EvdevDevice& EvdevDevice::operator=(EvdevDevice&& other) noexcept {
    if (this != &other) {
        close_resources();
        fd_ = std::exchange(other.fd_, -1);
        dev_ = std::exchange(other.dev_, nullptr);
        path_ = std::move(other.path_);
        grabbed_ = std::exchange(other.grabbed_, false);
        writable_ = std::exchange(other.writable_, false);
    }
    return *this;
}

void EvdevDevice::close_resources() noexcept {
    if (dev_ != nullptr) {
        if (grabbed_) {
            libevdev_grab(dev_, LIBEVDEV_UNGRAB);
            grabbed_ = false;
        }
        libevdev_free(dev_);
        dev_ = nullptr;
    }
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

std::expected<EvdevDevice, std::string> EvdevDevice::open(const std::string& path) {
    // Prefer O_RDWR so LED/SND/SW state from the compositor can be mirrored
    // to the physical device (M21); fall back to read-only where write
    // access is denied (mirroring then simply does nothing for that device).
    int fd = ::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    bool writable = fd >= 0;
    if (fd < 0 && (errno == EACCES || errno == EPERM)) {
        fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        writable = false;
    }
    if (fd < 0) {
        return std::unexpected(std::format("Failed to open '{}': {}", path, std::strerror(errno)));
    }

    libevdev* dev = nullptr;
    int rc = libevdev_new_from_fd(fd, &dev);
    if (rc < 0) {
        ::close(fd);
        return std::unexpected(
            std::format("libevdev_new_from_fd failed for '{}': {}", path, std::strerror(-rc)));
    }

    EvdevDevice out;
    out.fd_ = fd;
    out.dev_ = dev;
    out.path_ = path;
    out.writable_ = writable;
    return out;
}

std::vector<uint16_t> EvdevDevice::pressed_key_codes() const {
    std::vector<uint16_t> out;
    if (dev_ == nullptr || !libevdev_has_event_type(dev_, EV_KEY)) {
        return out;
    }
    for (unsigned int code = 0; code <= KEY_MAX; ++code) {
        if (libevdev_has_event_code(dev_, EV_KEY, code) &&
            libevdev_get_event_value(dev_, EV_KEY, code) > 0) {
            out.push_back(static_cast<uint16_t>(code));
        }
    }
    return out;
}

bool EvdevDevice::has_event_code(unsigned int type, unsigned int code) const noexcept {
    return dev_ != nullptr && libevdev_has_event_code(dev_, type, code);
}

bool EvdevDevice::write_event(uint16_t type, uint16_t code, int32_t value) noexcept {
    if (!writable_ || fd_ < 0) {
        return false;
    }
    input_event ev{};
    ev.type = type;
    ev.code = code;
    ev.value = value;
    size_t written = 0;
    const char* buf = reinterpret_cast<const char*>(&ev);
    while (written < sizeof(ev)) {
        ssize_t n = ::write(fd_, buf + written, sizeof(ev) - written);
        if (n > 0) {
            written += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

std::string EvdevDevice::name() const {
    if (dev_ == nullptr) {
        return {};
    }
    const char* n = libevdev_get_name(dev_);
    return n != nullptr ? std::string(n) : std::string{};
}

uint16_t EvdevDevice::vendor_id() const noexcept {
    return dev_ != nullptr ? static_cast<uint16_t>(libevdev_get_id_vendor(dev_)) : 0;
}

uint16_t EvdevDevice::product_id() const noexcept {
    return dev_ != nullptr ? static_cast<uint16_t>(libevdev_get_id_product(dev_)) : 0;
}

uint16_t EvdevDevice::bus_type() const noexcept {
    return dev_ != nullptr ? static_cast<uint16_t>(libevdev_get_id_bustype(dev_)) : 0;
}

bool EvdevDevice::is_virtual_self() const {
    // Only *our* uinput devices are rejected. Other tools' virtual devices
    // (BUS_VIRTUAL) are legitimate remap sources for users who chain them (M23).
    // "ubuntu-mouse-remap:" is the pre-rename name; still reject its devices
    // so a not-yet-migrated old daemon's virtual devices are not grabbed.
    if (name().starts_with("input-remapper:") || name().starts_with("ubuntu-mouse-remap:")) {
        return true;
    }
    constexpr uint16_t kVirtualVendor = 0x1209;
    return bus_type() == BUS_VIRTUAL && vendor_id() == kVirtualVendor &&
           (product_id() == 0x554d || product_id() == 0x554e || product_id() == 0x554f);
}

bool EvdevDevice::has_keyboard_keys() const noexcept {
    if (dev_ == nullptr || !libevdev_has_event_type(dev_, EV_KEY)) {
        return false;
    }
    return libevdev_has_event_code(dev_, EV_KEY, KEY_A) ||
           libevdev_has_event_code(dev_, EV_KEY, KEY_ENTER) ||
           libevdev_has_event_code(dev_, EV_KEY, KEY_SPACE) ||
           libevdev_has_event_code(dev_, EV_KEY, KEY_ESC);
}

bool EvdevDevice::has_mouse_buttons() const noexcept {
    if (dev_ == nullptr || !libevdev_has_event_type(dev_, EV_KEY)) {
        return false;
    }
    return libevdev_has_event_code(dev_, EV_KEY, BTN_LEFT) ||
           libevdev_has_event_code(dev_, EV_KEY, BTN_RIGHT) ||
           libevdev_has_event_code(dev_, EV_KEY, BTN_MIDDLE) ||
           libevdev_has_event_code(dev_, EV_KEY, BTN_SIDE);
}

bool EvdevDevice::has_rel_axes() const noexcept {
    return dev_ != nullptr && libevdev_has_event_type(dev_, EV_REL);
}

bool EvdevDevice::any_key_pressed() const {
    if (dev_ == nullptr || !libevdev_has_event_type(dev_, EV_KEY)) {
        return false;
    }
    for (unsigned int code = 0; code <= KEY_MAX; ++code) {
        if (libevdev_has_event_code(dev_, EV_KEY, code)) {
            if (libevdev_get_event_value(dev_, EV_KEY, code) > 0) {
                return true;
            }
        }
    }
    return false;
}

std::expected<void, std::string> EvdevDevice::grab_safe(uint32_t timeout_ms) {
    if (dev_ == nullptr) {
        return std::unexpected("Device not open");
    }
    if (grabbed_) {
        return {};
    }

    if (!read_events([](const InputEvent&) {})) {
        return std::unexpected(std::format("Device '{}' disconnected before grab", path_));
    }

    // Defense in depth (H6): validate_config caps this at 10000, but the
    // grab wait blocks the epoll loop, so clamp here regardless of caller.
    const uint32_t bounded_ms = std::min<uint32_t>(timeout_ms, 10000);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(bounded_ms);
    while (any_key_pressed()) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            break;
        }
        const auto rem_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const int wait_ms = static_cast<int>(std::clamp<int64_t>(rem_ms, 1, 20));
        pollfd pfd{fd_, POLLIN, 0};
        ::poll(&pfd, 1, wait_ms);
        if (!read_events([](const InputEvent&) {})) {
            return std::unexpected(std::format("Device '{}' disconnected during grab wait", path_));
        }
    }

    int rc = libevdev_grab(dev_, LIBEVDEV_GRAB);
    if (rc < 0) {
        return std::unexpected(
            std::format("Failed to grab '{}': {}", path_, std::strerror(-rc)));
    }
    grabbed_ = true;

    // L12 grab TOCTOU mitigation: a press landing between the last
    // any_key_pressed() check and EVIOCGRAB is already queued on this fd.
    // Drain it now (updating libevdev's kernel-state view) so the caller can
    // reconcile via pressed_key_codes() and emit the proper virtual/
    // passthrough press itself, instead of losing the event to a silently
    // discarded pre-grab read. Residual window: a press the compositor
    // itself read in the microseconds before the grab ioctl still leaked
    // on the physical device; the daemon-emitted press/release pair on the
    // passthrough/virtual device keeps compositor state consistent.
    (void)read_events([](const InputEvent&) {});

    log_info("Grabbed device '{}' ({})", name(), path_);
    return {};
}

void EvdevDevice::ungrab() {
    if (dev_ != nullptr && grabbed_) {
        int rc = libevdev_grab(dev_, LIBEVDEV_UNGRAB);
        if (rc < 0) {
            log_warn("Failed to ungrab '{}' ({}): {}", name(), path_, std::strerror(-rc));
            return;  // keep grabbed_ accurate; close_resources retries at teardown
        }
        grabbed_ = false;
        log_info("Ungrabbed device '{}' ({})", name(), path_);
    }
}

}  // namespace input_remapper
