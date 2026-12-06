#pragma once

#include "daemon/evdev_device.hpp"

#include <cstdint>
#include <expected>
#include <libevdev/libevdev-uinput.h>
#include <libevdev/libevdev.h>
#include <string>

namespace umr {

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

    void emit(uint16_t type, uint16_t code, int32_t value) noexcept;
    void sync() noexcept;

    [[nodiscard]] bool valid() const noexcept { return uidev_ != nullptr; }
    [[nodiscard]] std::string devnode() const;

private:
    libevdev* tmpl_{nullptr};
    libevdev_uinput* uidev_{nullptr};

    void close_resources() noexcept;
};

}  // namespace umr
