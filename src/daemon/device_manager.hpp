#pragma once

#include "common/config.hpp"
#include "common/ipc_protocol.hpp"
#include "daemon/evdev_device.hpp"
#include "daemon/uinput_device.hpp"
#include "engine/remap_engine.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <expected>
#include <functional>
#include <linux/input-event-codes.h>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace input_remapper {

struct ManagedDevice {
    EvdevDevice evdev;
    std::optional<UinputDevice> passthrough;
    std::unique_ptr<RemapEngine> engine;
    std::string matched_profile;
};

/// Discovers physical input devices, tracks hotplug via udev, applies YAML profiles,
/// and routes input events through RemapEngine to passthrough / virtual emitters.
///
/// The shared virtual keyboard/mouse outputs are reference-counted here (in
/// addition to per-engine refcounting) so two physical devices driving the
/// same output cannot prematurely release each other's keys (H4).
///
/// LED/SW/SND state written by the compositor to a virtual device is read
/// back from its uinput fd and mirrored to the physical device(s) (M21).
/// Force-feedback upload/playback is *not* forwarded: effect IDs are
/// per-device, so a faithful FF bridge would need an upload-handshake proxy.
///
/// Devices whose open/grab/read fails transiently are retried on a timed
/// exponential-backoff schedule (M22), independent of udev events.
class DeviceManager {
public:
    using CaptureCallback = std::function<void(const ipc::CaptureEvent&)>;
    using MonitorCallback = std::function<void(const ipc::MonitorEvent&)>;
    /// Returns false if the fd could not be registered with / removed from epoll.
    using FdChangeCallback = std::function<bool(int fd, bool add)>;

    static constexpr int kMaxRetryAttempts = 10;

    DeviceManager() = default;

    /// Initializes the shared virtual keyboard and virtual mouse uinput devices.
    std::expected<void, std::string> init();

    /// Stores the epoll registration callback used for uinput event fds
    /// (passthrough LED reads, virtual-keyboard LED reads). Safe to call
    /// before init() and again from the run loop (registration is once-only).
    void set_fd_change_callback(FdChangeCallback cb);

    /// Scans /dev/input/event* and registers all eligible physical keyboards/mice.
    void scan_initial(const AppConfig& cfg, const FdChangeCallback& on_fd_change);

    /// Handles a udev "add"/"change"/"remove" event for a /dev/input/event* node.
    /// "change" retries configuration/grab for an already-known device (M22).
    void handle_udev_event(const std::string& action,
                           const std::string& devnode,
                           const AppConfig& cfg,
                           const FdChangeCallback& on_fd_change);

    /// Re-evaluates all devices against a new AppConfig (flushing active keys first,
    /// then re-pressing keys still physically held so they do not die, M16).
    void apply_config(const AppConfig& cfg);

    /// Processes all pending events on the given fd: a physical evdev fd, a
    /// passthrough uinput fd (LED/SW/SND mirroring), or the virtual
    /// keyboard uinput fd. Returns false if the device was disconnected
    /// and removed.
    bool process_fd(int fd,
                    const CaptureCallback& on_capture,
                    const MonitorCallback& on_monitor,
                    const FdChangeCallback& on_fd_change);

    /// Schedules a timed retry for `path` (M22). The default delay uses
    /// exponential backoff from successive attempts; an explicit delay is
    /// mainly for tests.
    void schedule_retry(const std::string& path);
    void schedule_retry(const std::string& path, std::chrono::steady_clock::duration delay);

    /// Attempts all retries whose backoff has expired. Returns how many
    /// devices were attempted this call.
    size_t retry_due_devices(const FdChangeCallback& on_fd_change);

    [[nodiscard]] size_t pending_retry_count() const noexcept { return pending_retries_.size(); }

    /// Milliseconds until the next due retry, or -1 if no retries are pending.
    [[nodiscard]] int next_retry_timeout_ms() const noexcept;

    /// Exponential backoff: 1s, 2s, 4s, … capped at 30s.
    [[nodiscard]] static int retry_delay_ms(int attempts) noexcept;

    /// Pauses or resumes remapping across all devices.
    void set_paused(bool paused);
    [[nodiscard]] bool is_paused() const noexcept { return paused_; }

    /// Releases all held virtual keys and ungrabs all devices.
    void ungrab_all();

    [[nodiscard]] std::vector<ipc::DeviceInfo> list_devices() const;
    [[nodiscard]] size_t active_grabbed_count() const noexcept;
    [[nodiscard]] uint64_t events_processed() const noexcept { return events_processed_; }

    /// Forget all manager-held virtual output refcounts (used on teardown,
    /// after every engine has been flushed). Resets shared-output state.
    void reset_virtual_refcounts() noexcept {
        virtual_keyboard_refcount_.fill(0);
        virtual_mouse_refcount_.fill(0);
    }

private:
    struct PendingRetry {
        std::chrono::steady_clock::time_point next_attempt{};
        int attempts{0};
    };

    UinputDevice virtual_keyboard_;
    UinputDevice virtual_mouse_;
    std::unordered_map<std::string, ManagedDevice> devices_;
    std::unordered_map<int, std::string> fd_to_path_;
    /// Passthrough uinput event fd -> physical device path (LED mirroring).
    std::unordered_map<int, std::string> passthrough_fd_to_path_;
    int virtual_keyboard_event_fd_{-1};
    FdChangeCallback fd_change_cb_;
    std::unordered_map<std::string, PendingRetry> pending_retries_;
    bool paused_{false};
    uint64_t events_processed_{0};
    AppConfig current_config_{};
    std::array<uint16_t, KEY_MAX + 1> virtual_keyboard_refcount_{};
    std::array<uint16_t, KEY_MAX + 1> virtual_mouse_refcount_{};

    enum class ConfigureResult : uint8_t {
        NotNeeded = 0,
        Grabbed = 1,
        Failed = 2,
    };

    void try_add_device(const std::string& path,
                        const AppConfig& cfg,
                        const FdChangeCallback& on_fd_change);
    void remove_device(const std::string& path,
                       const FdChangeCallback& on_fd_change,
                       bool schedule_reopen = true);
    ConfigureResult configure_device(ManagedDevice& dev, const AppConfig& cfg);
    void emit_batch(ManagedDevice& dev, const OutputBatch& batch);
    /// Applies cross-device refcounting for one virtual EV_KEY event.
    /// Returns true if the event should be forwarded to uinput.
    bool filter_virtual_key(uint16_t code, int32_t value, bool mouse_target) noexcept;

    /// Registers (once) the passthrough uinput fd for LED reads; unregisters
    /// it (idempotent) before the passthrough device is destroyed.
    void register_passthrough_fd(ManagedDevice& dev);
    void unregister_passthrough_fd(ManagedDevice& dev);
    /// Handles readable uinput event fds. Returns true if `fd` was one.
    bool process_uinput_fd(int fd);

    static const DeviceProfile* match_profile(const EvdevDevice& dev, const AppConfig& cfg);
};

}  // namespace input_remapper
