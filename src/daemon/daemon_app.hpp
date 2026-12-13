#pragma once

#include "common/config.hpp"
#include "daemon/device_manager.hpp"
#include "daemon/ipc_server.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <string>

struct udev;
struct udev_monitor;

namespace input_remapper {

struct DaemonOptions {
    std::string config_path{kDefaultConfigPath};
    std::string socket_path{kDefaultSocketPath};
    bool foreground{false};
    bool verbose{false};
};

/// Coordinates the epoll event loop, udev hotplug, signals, IPC server, and DeviceManager.
class DaemonApp {
public:
    explicit DaemonApp(DaemonOptions opts);
    ~DaemonApp();

    DaemonApp(const DaemonApp&) = delete;
    DaemonApp& operator=(const DaemonApp&) = delete;

    std::expected<void, std::string> init();
    int run();

private:
    DaemonOptions opts_;
    AppConfig config_;
    DeviceManager device_manager_;
    IpcServer ipc_server_;

    int epoll_fd_{-1};
    int signal_fd_{-1};
    udev* udev_{nullptr};
    udev_monitor* udev_mon_{nullptr};
    int udev_fd_{-1};
    bool running_{false};
    std::chrono::steady_clock::time_point started_at_{};
    std::chrono::steady_clock::time_point last_reload_{};
    bool have_last_reload_{false};

    bool epoll_update(int fd, bool add);
    void load_initial_config();
    std::expected<void, std::string> reload_config(const std::string& path_override = {},
                                                   bool rate_limit = true);
    std::string handle_ipc_command(const ipc::Command& cmd, int client_fd);
    void handle_signal();
    void handle_udev();
    void cleanup() noexcept;
};

}  // namespace input_remapper
