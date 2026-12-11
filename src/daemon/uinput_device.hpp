#pragma once

#include "daemon/evdev_device.hpp"

#include <cstdint>
#include <expected>
#include <libevdev/libevdev-uinput.h>
#include <libevdev/libevdev.h>
#include <string>

namespace input_remapper {

/// RAII wrapper around a virtual /dev/uinput device managed via libevdev_uinput.
class UinputDevice {
public:
    UinputDevice() = default;
    ~UinputDevice();

    UinputDevice(const UinputDevice&) = delete;
    UinputDevice& operator=(const UinputDevice&) = delete;
    UinputDevice(UinputDevice&& other) noexcept;
    UinputDevice& operator=(UinputDevice&& other) noexcept;

    /// Creates a mirrored passthrough virtual device cloning capabilities of `src`.
    static std::expected<UinputDevice, std::string> create_passthrough(const EvdevDevice& src);

    /// Creates a dedicated virtual keyboard emitter (all standard KEY_* codes).
    static std::expected<UinputDevice, std::string> create_virtual_keyboard();

    /// Creates a dedicated virtual mouse emitter (BTN_LEFT..BTN_TASK + REL_X/Y/WHEEL).
    static std::expected<UinputDevice, std::string> create_virtual_mouse();

    /// Returns false when the uinput write failed (M19: callers must not
    /// silently lose events, releases included, without a trace).
    bool emit(uint16_t type, uint16_t code, int32_t value) noexcept;
    bool sync() noexcept;

    [[nodiscard]] bool valid() const noexcept { return uidev_ != nullptr; }
    [[nodiscard]] std::string devnode() const;

    /// The /dev/uinput fd backing this device (-1 if invalid). Kernel-to-user
    /// events (EV_LED/EV_SW written by the compositor, M21) are read from it.
    [[nodiscard]] int event_fd() const noexcept;

    /// Makes event_fd() non-blocking so it can be polled harmlessly.
    /// Returns false on failure. Emits already tolerate write errors (M19).
    bool enable_event_reading() noexcept;

    /// Reads one pending kernel-originated event. Returns false when none
    /// is pending (EAGAIN), on EOF, or when the device is invalid.
    bool read_kernel_event(InputEvent& out) noexcept;

private:
    libevdev* tmpl_{nullptr};
    libevdev_uinput* uidev_{nullptr};

    void close_resources() noexcept;
};

}  // namespace input_remapper
