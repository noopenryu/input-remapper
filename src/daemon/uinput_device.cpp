#include "daemon/uinput_device.hpp"

#include "common/logger.hpp"

#include <cstring>
#include <format>
#include <linux/input.h>
#include <utility>

namespace umr {
namespace {

constexpr uint16_t kVirtualVendor = 0x1209;
constexpr uint16_t kPassthroughProduct = 0x554d;
constexpr uint16_t kVirtualKbdProduct = 0x554e;
constexpr uint16_t kVirtualMouseProduct = 0x554f;

void copy_event_codes(const libevdev* src, libevdev* dst, unsigned int type, unsigned int max_code) {
    if (!libevdev_has_event_type(src, type)) {
        return;
    }
    libevdev_enable_event_type(dst, type);
    for (unsigned int code = 0; code <= max_code; ++code) {
        if (!libevdev_has_event_code(src, type, code)) {
            continue;
        }
        if (type == EV_ABS) {
            const input_absinfo* info = libevdev_get_abs_info(src, code);
            if (info == nullptr) {
                continue;
            }
            libevdev_enable_event_code(dst, type, code, info);
        } else if (type == EV_REP) {
            int val = libevdev_get_event_value(src, type, code);
            libevdev_enable_event_code(dst, type, code, &val);
        } else {
            libevdev_enable_event_code(dst, type, code, nullptr);
        }
    }
}

}  // namespace

UinputDevice::~UinputDevice() {
    close_resources();
}

UinputDevice::UinputDevice(UinputDevice&& other) noexcept
    : tmpl_(std::exchange(other.tmpl_, nullptr)),
      uidev_(std::exchange(other.uidev_, nullptr)) {}

UinputDevice& UinputDevice::operator=(UinputDevice&& other) noexcept {
    if (this != &other) {
        close_resources();
        tmpl_ = std::exchange(other.tmpl_, nullptr);
        uidev_ = std::exchange(other.uidev_, nullptr);
    }
    return *this;
}

void UinputDevice::close_resources() noexcept {
    if (uidev_ != nullptr) {
        libevdev_uinput_destroy(uidev_);
        uidev_ = nullptr;
    }
    if (tmpl_ != nullptr) {
        libevdev_free(tmpl_);
        tmpl_ = nullptr;
    }
}

std::expected<UinputDevice, std::string> UinputDevice::create_passthrough(const EvdevDevice& src) {
    const libevdev* raw = src.raw();
    if (raw == nullptr) {
        return std::unexpected("Source evdev device is null");
    }

    libevdev* tmpl = libevdev_new();
    if (tmpl == nullptr) {
        return std::unexpected("Failed to allocate libevdev template");
    }

    std::string virt_name = std::format("ubuntu-mouse-remap: {}", src.name());
    if (virt_name.size() >= 80) {
        virt_name.resize(79);
    }
    libevdev_set_name(tmpl, virt_name.c_str());
    libevdev_set_id_bustype(tmpl, BUS_VIRTUAL);
    libevdev_set_id_vendor(tmpl, kVirtualVendor);
    libevdev_set_id_product(tmpl, kPassthroughProduct);
    libevdev_set_id_version(tmpl, 1);

    libevdev_enable_event_type(tmpl, EV_SYN);
    copy_event_codes(raw, tmpl, EV_KEY, KEY_MAX);
    copy_event_codes(raw, tmpl, EV_REL, REL_MAX);
    copy_event_codes(raw, tmpl, EV_ABS, ABS_MAX);
    copy_event_codes(raw, tmpl, EV_MSC, MSC_MAX);
    copy_event_codes(raw, tmpl, EV_LED, LED_MAX);
    copy_event_codes(raw, tmpl, EV_SW, SW_MAX);
    copy_event_codes(raw, tmpl, EV_REP, REP_MAX);

    libevdev_uinput* uidev = nullptr;
    int rc = libevdev_uinput_create_from_device(tmpl, LIBEVDEV_UINPUT_OPEN_MANAGED, &uidev);
    if (rc < 0) {
        libevdev_free(tmpl);
        return std::unexpected(
            std::format("Failed to create passthrough uinput for '{}': {}", src.name(), std::strerror(-rc)));
    }

    UinputDevice out;
    out.tmpl_ = tmpl;
    out.uidev_ = uidev;
    log_debug("Created passthrough uinput '{}' ({})", virt_name, out.devnode());
    return out;
}

std::expected<UinputDevice, std::string> UinputDevice::create_virtual_keyboard() {
    libevdev* tmpl = libevdev_new();
    if (tmpl == nullptr) {
        return std::unexpected("Failed to allocate libevdev template for virtual keyboard");
    }

    libevdev_set_name(tmpl, "ubuntu-mouse-remap: virtual keyboard");
    libevdev_set_id_bustype(tmpl, BUS_VIRTUAL);
    libevdev_set_id_vendor(tmpl, kVirtualVendor);
    libevdev_set_id_product(tmpl, kVirtualKbdProduct);
    libevdev_set_id_version(tmpl, 1);

    libevdev_enable_event_type(tmpl, EV_SYN);
    libevdev_enable_event_type(tmpl, EV_KEY);

    for (unsigned int code = KEY_ESC; code <= KEY_MAX; ++code) {
        // Keep mouse buttons on the dedicated virtual mouse so udev/libinput classifies cleanly.
        if (code >= BTN_MISC && code <= BTN_TASK) {
            continue;
        }
        if (libevdev_event_code_get_name(EV_KEY, code) != nullptr) {
            libevdev_enable_event_code(tmpl, EV_KEY, code, nullptr);
        }
    }

    libevdev_uinput* uidev = nullptr;
    int rc = libevdev_uinput_create_from_device(tmpl, LIBEVDEV_UINPUT_OPEN_MANAGED, &uidev);
    if (rc < 0) {
        libevdev_free(tmpl);
        return std::unexpected(
            std::format("Failed to create virtual keyboard uinput: {}", std::strerror(-rc)));
    }

    UinputDevice out;
    out.tmpl_ = tmpl;
    out.uidev_ = uidev;
    log_info("Created virtual keyboard ({})", out.devnode());
    return out;
}

std::expected<UinputDevice, std::string> UinputDevice::create_virtual_mouse() {
    libevdev* tmpl = libevdev_new();
    if (tmpl == nullptr) {
        return std::unexpected("Failed to allocate libevdev template for virtual mouse");
    }

    libevdev_set_name(tmpl, "ubuntu-mouse-remap: virtual mouse");
    libevdev_set_id_bustype(tmpl, BUS_VIRTUAL);
    libevdev_set_id_vendor(tmpl, kVirtualVendor);
    libevdev_set_id_product(tmpl, kVirtualMouseProduct);
    libevdev_set_id_version(tmpl, 1);

    libevdev_enable_event_type(tmpl, EV_SYN);
    libevdev_enable_event_type(tmpl, EV_KEY);
    for (unsigned int code = BTN_LEFT; code <= BTN_TASK; ++code) {
        libevdev_enable_event_code(tmpl, EV_KEY, code, nullptr);
    }

    libevdev_enable_event_type(tmpl, EV_REL);
    libevdev_enable_event_code(tmpl, EV_REL, REL_X, nullptr);
    libevdev_enable_event_code(tmpl, EV_REL, REL_Y, nullptr);
    libevdev_enable_event_code(tmpl, EV_REL, REL_WHEEL, nullptr);
    libevdev_enable_event_code(tmpl, EV_REL, REL_HWHEEL, nullptr);

    libevdev_uinput* uidev = nullptr;
    int rc = libevdev_uinput_create_from_device(tmpl, LIBEVDEV_UINPUT_OPEN_MANAGED, &uidev);
    if (rc < 0) {
        libevdev_free(tmpl);
        return std::unexpected(
            std::format("Failed to create virtual mouse uinput: {}", std::strerror(-rc)));
    }

    UinputDevice out;
    out.tmpl_ = tmpl;
    out.uidev_ = uidev;
    log_info("Created virtual mouse ({})", out.devnode());
    return out;
}

void UinputDevice::emit(uint16_t type, uint16_t code, int32_t value) noexcept {
    if (uidev_ != nullptr) {
        libevdev_uinput_write_event(uidev_, type, code, value);
    }
}

void UinputDevice::sync() noexcept {
    emit(EV_SYN, SYN_REPORT, 0);
}

std::string UinputDevice::devnode() const {
    if (uidev_ == nullptr) {
        return {};
    }
    const char* node = libevdev_uinput_get_devnode(uidev_);
    return node != nullptr ? std::string(node) : std::string{};
}

}  // namespace umr
