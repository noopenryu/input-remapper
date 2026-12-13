#include "daemon/uinput_device.hpp"

#include "common/logger.hpp"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <linux/input.h>
#include <string_view>
#include <unistd.h>
#include <utility>

namespace input_remapper {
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

    std::string virt_name = std::format("input-remapper: {}", src.name());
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
    // Power / sound capabilities survive passthrough; EV_FF is intentionally
    // omitted because uinput UI_DEV_CREATE rejects EV_FF with -EINVAL when
    // ff_effects_max is 0 (and FF forwarding is unsupported, per docs) (C1).
    copy_event_codes(raw, tmpl, EV_PWR, KEY_MAX);
    copy_event_codes(raw, tmpl, EV_SND, SND_MAX);

    for (unsigned int prop = 0; prop <= INPUT_PROP_MAX; ++prop) {
        if (libevdev_has_property(raw, prop)) {
            libevdev_enable_property(tmpl, prop);
        }
    }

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

    libevdev_set_name(tmpl, "input-remapper: virtual keyboard");
    libevdev_set_id_bustype(tmpl, BUS_VIRTUAL);
    libevdev_set_id_vendor(tmpl, kVirtualVendor);
    libevdev_set_id_product(tmpl, kVirtualKbdProduct);
    libevdev_set_id_version(tmpl, 1);

    libevdev_enable_event_type(tmpl, EV_SYN);
    libevdev_enable_event_type(tmpl, EV_KEY);

    for (unsigned int code = KEY_RESERVED + 1; code <= KEY_MAX; ++code) {
        // Enable only KEY_* codes so udev/libinput classifies this device
        // purely as a keyboard without bogus mouse/touchpad/gamepad BTN_* bits (C2).
        const char* name = libevdev_event_code_get_name(EV_KEY, code);
        if (name != nullptr && std::string_view(name).starts_with("KEY_")) {
            libevdev_enable_event_code(tmpl, EV_KEY, code, nullptr);
        }
    }

    // Enable EV_LED so compositor LED updates reach event_fd() for mirroring
    // to physical keyboards (C2/M21).
    libevdev_enable_event_type(tmpl, EV_LED);
    for (unsigned int led : {LED_NUML, LED_CAPSL, LED_SCROLLL, LED_COMPOSE, LED_KANA}) {
        libevdev_enable_event_code(tmpl, EV_LED, led, nullptr);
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

    libevdev_set_name(tmpl, "input-remapper: virtual mouse");
    libevdev_set_id_bustype(tmpl, BUS_VIRTUAL);
    libevdev_set_id_vendor(tmpl, kVirtualVendor);
    libevdev_set_id_product(tmpl, kVirtualMouseProduct);
    libevdev_set_id_version(tmpl, 1);

    libevdev_enable_event_type(tmpl, EV_SYN);
    libevdev_enable_event_type(tmpl, EV_KEY);
    for (unsigned int code = BTN_MISC; code <= BTN_TASK; ++code) {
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

bool UinputDevice::emit(uint16_t type, uint16_t code, int32_t value) noexcept {
    if (uidev_ == nullptr) {
        return false;
    }
    return libevdev_uinput_write_event(uidev_, type, code, value) >= 0;
}

bool UinputDevice::sync() noexcept {
    return emit(EV_SYN, SYN_REPORT, 0);
}

int UinputDevice::event_fd() const noexcept {
    return uidev_ != nullptr ? libevdev_uinput_get_fd(uidev_) : -1;
}

bool UinputDevice::enable_event_reading() noexcept {
    int fd = event_fd();
    if (fd < 0) return false;
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

bool UinputDevice::read_kernel_event(InputEvent& out) noexcept {
    int fd = event_fd();
    if (fd < 0) return false;
    input_event ev{};
    size_t got = 0;
    char* buf = reinterpret_cast<char*>(&ev);
    while (got < sizeof(ev)) {
        ssize_t n = ::read(fd, buf + got, sizeof(ev) - got);
        if (n > 0) {
            got += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        return false;  // EAGAIN (nothing pending), EOF, or error
    }
    out = InputEvent{ev.type, ev.code, ev.value};
    return true;
}

std::string UinputDevice::devnode() const {
    if (uidev_ == nullptr) {
        return {};
    }
    const char* node = libevdev_uinput_get_devnode(uidev_);
    return node != nullptr ? std::string(node) : std::string{};
}

}  // namespace input_remapper
