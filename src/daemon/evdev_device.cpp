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

namespace umr {

EvdevDevice::~EvdevDevice() {
    close_resources();
}

EvdevDevice::EvdevDevice(EvdevDevice&& other) noexcept
    : fd_(std::exchange(other.fd_, -1)),
      dev_(std::exchange(other.dev_, nullptr)),
      path_(std::move(other.path_)),
      grabbed_(std::exchange(other.grabbed_, false)) {}

EvdevDevice& EvdevDevice::operator=(EvdevDevice&& other) noexcept {
    if (this != &other) {
        close_resources();
        fd_ = std::exchange(other.fd_, -1);
        dev_ = std::exchange(other.dev_, nullptr);
        path_ = std::move(other.path_);
        grabbed_ = std::exchange(other.grabbed_, false);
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
    int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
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
    return out;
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
    if (bus_type() == BUS_VIRTUAL) {
        return true;
    }
    return name().starts_with("ubuntu-mouse-remap:");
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

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (any_key_pressed() && std::chrono::steady_clock::now() < deadline) {
        pollfd pfd{fd_, POLLIN, 0};
        ::poll(&pfd, 1, 20);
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
    log_info("Grabbed device '{}' ({})", name(), path_);
    return {};
}

void EvdevDevice::ungrab() {
    if (dev_ != nullptr && grabbed_) {
        libevdev_grab(dev_, LIBEVDEV_UNGRAB);
        grabbed_ = false;
        log_info("Ungrabbed device '{}' ({})", name(), path_);
    }
}

}  // namespace umr
