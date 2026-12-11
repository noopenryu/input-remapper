#pragma once

#include "engine/event_types.hpp"

#include <cstdint>
#include <expected>
#include <libevdev/libevdev.h>
#include <string>
#include <vector>

namespace input_remapper {

/// RAII wrapper around a non-blocking /dev/input/event* file descriptor and libevdev handle.
class EvdevDevice {
public:
    EvdevDevice() = default;
    ~EvdevDevice();

    EvdevDevice(const EvdevDevice&) = delete;
    EvdevDevice& operator=(const EvdevDevice&) = delete;
    EvdevDevice(EvdevDevice&& other) noexcept;
    EvdevDevice& operator=(EvdevDevice&& other) noexcept;

    static std::expected<EvdevDevice, std::string> open(const std::string& path);

    [[nodiscard]] int fd() const noexcept { return fd_; }
    [[nodiscard]] const std::string& path() const noexcept { return path_; }
    [[nodiscard]] std::string name() const;
    [[nodiscard]] uint16_t vendor_id() const noexcept;
    [[nodiscard]] uint16_t product_id() const noexcept;
    [[nodiscard]] uint16_t bus_type() const noexcept;

    /// Returns true if this device is one of our own virtual uinput devices.
    [[nodiscard]] bool is_virtual_self() const;
    [[nodiscard]] bool has_keyboard_keys() const noexcept;
    [[nodiscard]] bool has_mouse_buttons() const noexcept;
    [[nodiscard]] bool has_rel_axes() const noexcept;
    [[nodiscard]] bool is_grabbed() const noexcept { return grabbed_; }
    [[nodiscard]] const libevdev* raw() const noexcept { return dev_; }

    /// Returns true if any EV_KEY code is currently held down.
    [[nodiscard]] bool any_key_pressed() const;

    /// All EV_KEY codes the kernel currently reports as pressed (L12: used
    /// to reconcile state for keys pressed in the grab race window).
    [[nodiscard]] std::vector<uint16_t> pressed_key_codes() const;

    [[nodiscard]] bool writable() const noexcept { return writable_; }
    [[nodiscard]] bool has_event_code(unsigned int type, unsigned int code) const noexcept;

    /// Writes one event to the physical device (EV_LED/EV_SND/EV_SW mirroring,
    /// M21). Returns false when not opened writable or the write fails.
    bool write_event(uint16_t type, uint16_t code, int32_t value) noexcept;

    /// Waits up to timeout_ms for held keys to release, then acquires EVIOCGRAB.
    std::expected<void, std::string> grab_safe(uint32_t timeout_ms);
    void ungrab();

    /// Reads all pending events, handling SYN_DROPPED sync frames.
    /// Returns false on disconnect-class errors (-ENODEV/-EIO and other
    /// non-EINTR/EAGAIN read failures); the SYN_DROPPED event itself is
    /// never forwarded downstream — libevdev's sync resync events are (M31).
    template <typename Callback>
    bool read_events(Callback&& cb);

private:
    int fd_{-1};
    libevdev* dev_{nullptr};
    std::string path_;
    bool grabbed_{false};
    bool writable_{false};

    void close_resources() noexcept;
};

template <typename Callback>
bool EvdevDevice::read_events(Callback&& cb) {
    if (dev_ == nullptr) {
        return false;
    }

    input_event ev{};
    unsigned int flags = LIBEVDEV_READ_FLAG_NORMAL;
    while (true) {
        int rc = libevdev_next_event(dev_, flags, &ev);
        if (rc == LIBEVDEV_READ_STATUS_SYNC) {
            flags = LIBEVDEV_READ_FLAG_SYNC;
            if (!(ev.type == EV_SYN && ev.code == SYN_DROPPED)) {
                cb(InputEvent{ev.type, ev.code, ev.value});
            }
            continue;
        }
        if (rc == LIBEVDEV_READ_STATUS_SUCCESS) {
            flags = LIBEVDEV_READ_FLAG_NORMAL;
            if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
                continue;  // never forward SYN_DROPPED as a normal event (M31)
            }
            cb(InputEvent{ev.type, ev.code, ev.value});
            continue;
        }
        if (rc == -EINTR) {
            continue;
        }
        if (rc == -EAGAIN) {
            if (flags == LIBEVDEV_READ_FLAG_SYNC) {
                flags = LIBEVDEV_READ_FLAG_NORMAL;
                continue;
            }
            return true;
        }
        if (rc == -ENODEV) {
            return false;
        }
        return false;
    }
}

}  // namespace input_remapper
