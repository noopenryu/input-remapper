#pragma once

#include "common/config.hpp"
#include "common/ipc_protocol.hpp"
#include "daemon/evdev_device.hpp"
#include "daemon/uinput_device.hpp"
#include "engine/remap_engine.hpp"

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace umr {

struct ManagedDevice {
    EvdevDevice evdev;
    std::optional<UinputDevice> passthrough;
    std::unique_ptr<RemapEngine> engine;
    std::string matched_profile;
};

/// Discovers physical input devices, tracks hotplug via udev, applies YAML profiles,
/// and routes input events through RemapEngine to passthrough / virtual emitters.
class DeviceManager {
public:
    using CaptureCallback = std::function<void(const ipc::CaptureEvent&)>;
    using MonitorCallback = std::function<void(const ipc::MonitorEvent&)>;
    using FdChangeCallback = std::function<void(int fd, bool add)>;

    DeviceManager() = default;

    /// Initializes the shared virtual keyboard and virtual mouse uinput devices.
    std::expected<void, std::string> init();

    /// Scans /dev/input/event* and registers all eligible physical keyboards/mice.
    void scan_initial(const AppConfig& cfg, const FdChangeCallback& on_fd_change);

    /// Handles a udev "add" or "remove" event for a /dev/input/event* device node.
    void handle_udev_event(const std::string& action,
                           const std::string& devnode,
                           const AppConfig& cfg,
                           const FdChangeCallback& on_fd_change);

    /// Re-evaluates all devices against a new AppConfig (flushing active keys first).
    void apply_config(const AppConfig& cfg);

    /// Processes all pending kernel events on the given evdev fd.
    /// Returns false if the device was disconnected and removed.
    bool process_fd(int fd,
                    const CaptureCallback& on_capture,
                    const MonitorCallback& on_monitor,
                    const FdChangeCallback& on_fd_change);

    /// Pauses or resumes remapping across all devices.
    void set_paused(bool paused);
    [[nodiscard]] bool is_paused() const noexcept { return paused_; }

    /// Releases all held virtual keys and ungrabs all devices.
    void ungrab_all();

    [[nodiscard]] std::vector<ipc::DeviceInfo> list_devices() const;
    [[nodiscard]] size_t active_grabbed_count() const noexcept;
    [[nodiscard]] uint64_t events_processed() const noexcept { return events_processed_; }

private:
    UinputDevice virtual_keyboard_;
    UinputDevice virtual_mouse_;
    std::unordered_map<std::string, ManagedDevice> devices_;
    std::unordered_map<int, std::string> fd_to_path_;
    bool paused_{false};
    uint64_t events_processed_{0};

    void try_add_device(const std::string& path,
                        const AppConfig& cfg,
                        const FdChangeCallback& on_fd_change);
    void remove_device(const std::string& path, const FdChangeCallback& on_fd_change);
    void configure_device(ManagedDevice& dev, const AppConfig& cfg);
    void emit_batch(ManagedDevice& dev, const OutputBatch& batch);

    static const DeviceProfile* match_profile(const EvdevDevice& dev, const AppConfig& cfg);
};

}  // namespace umr
